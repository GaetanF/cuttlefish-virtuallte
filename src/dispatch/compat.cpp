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

#include "dispatch/compat.h"

#include <string>
#include <string_view>

#include "dispatch/files.h"
#include "dispatch/sha256.h"

namespace cuttlefish::dispatch {
namespace {

constexpr size_t kMaxManifestSize = 1024 * 1024;

bool IsHex64(const std::string& s) {
  if (s.size() != 64) {
    return false;
  }
  for (char c : s) {
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
      return false;
    }
  }
  return true;
}

bool IsFlagName(std::string_view s) {
  if (s.empty()) {
    return false;
  }
  for (char c : s) {
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
          (c >= '0' && c <= '9') || c == '_')) {
      return false;
    }
  }
  return true;
}

// Reads a JSON object's members strictly: every key must be handled.
class Reader {
 public:
  Reader(const std::string& path) : path_(path) {}

  bool Fail(const std::string& what) {
    if (error_.empty()) {
      error_ = path_ + ": " + what;
    }
    return false;
  }
  const std::string& error() const { return error_; }

  bool String(const json::Value* v, const std::string& where,
              std::string& out) {
    if (v == nullptr || !v->is_string() || v->as_string().empty()) {
      return Fail(where + " must be a non-empty string");
    }
    out = v->as_string();
    return true;
  }

  bool OnlyKeys(const json::Value& object, const std::string& where,
                std::initializer_list<std::string_view> keys) {
    if (!object.is_object()) {
      return Fail(where + " must be an object");
    }
    for (const auto& [name, value] : object.members()) {
      bool known = false;
      for (auto key : keys) {
        known = known || name == key;
      }
      if (!known) {
        return Fail(where + " has an unknown key \"" + name + "\"");
      }
    }
    return true;
  }

 private:
  std::string path_;
  std::string error_;
};

}  // namespace

std::string_view HostArch() {
#if defined(__x86_64__)
  return "amd64";
#elif defined(__aarch64__)
  return "arm64";
#else
#error "unsupported architecture"
#endif
}

tl::expected<Manifest, std::string> ParseManifest(const std::string& path,
                                                  std::string_view text) {
  auto doc = json::Parse(text);
  if (!doc) {
    return tl::unexpected(path + ": invalid JSON: " + doc.error());
  }
  Reader r(path);
  Manifest m;
  auto fail = [&r]() { return tl::unexpected(r.error()); };

  if (!r.OnlyKeys(*doc, "the manifest",
                  {"schema", "comment", "upstream", "cuttlefish_base",
                   "qualified_hosts_status", "qualified_hosts", "argv_flags",
                   "config_keys"})) {
    return fail();
  }
  const json::Value* schema = doc->Find("schema");
  if (schema == nullptr || !schema->is_integer() ||
      schema->as_integer() != kManifestSchema) {
    r.Fail("schema must be " + std::to_string(kManifestSchema));
    return fail();
  }

  const json::Value* upstream = doc->Find("upstream");
  if (upstream == nullptr ||
      !r.OnlyKeys(*upstream, "upstream", {"repository", "tag", "commit"}) ||
      !r.String(upstream->Find("tag"), "upstream.tag", m.upstream_tag) ||
      !r.String(upstream->Find("commit"), "upstream.commit",
                m.upstream_commit)) {
    r.Fail("upstream is required");
    return fail();
  }

  const json::Value* base = doc->Find("cuttlefish_base");
  if (base == nullptr ||
      !r.OnlyKeys(*base, "cuttlefish_base", {"min_version", "below_version"}) ||
      !r.String(base->Find("min_version"), "cuttlefish_base.min_version",
                m.base_min_version) ||
      !r.String(base->Find("below_version"), "cuttlefish_base.below_version",
                m.base_below_version)) {
    r.Fail("cuttlefish_base is required");
    return fail();
  }

  const json::Value* qualified = doc->Find("qualified_hosts");
  if (qualified == nullptr || !qualified->is_array()) {
    r.Fail("qualified_hosts must be an array (empty before qualification)");
    return fail();
  }
  for (const json::Value& item : qualified->items()) {
    QualifiedHost host;
    if (!r.OnlyKeys(item, "a qualified_hosts entry",
                    {"arch", "cuttlefish_base", "sha256", "comment"}) ||
        !r.String(item.Find("arch"), "qualified_hosts[].arch", host.arch) ||
        !r.String(item.Find("cuttlefish_base"),
                  "qualified_hosts[].cuttlefish_base", host.cuttlefish_base)) {
      return fail();
    }
    const json::Value* sums = item.Find("sha256");
    if (sums == nullptr || !sums->is_object()) {
      r.Fail("qualified_hosts[].sha256 must be an object");
      return fail();
    }
    for (const char* name : kFingerprintFiles) {
      const json::Value* sum = sums->Find(name);
      if (sum == nullptr || !sum->is_string() || !IsHex64(sum->as_string())) {
        r.Fail(std::string("qualified_hosts[].sha256.") + name +
               " must be 64 lowercase hex digits");
        return fail();
      }
      host.sha256[name] = sum->as_string();
    }
    if (sums->members().size() != std::size(kFingerprintFiles)) {
      r.Fail("qualified_hosts[].sha256 must have exactly assemble_cvd, "
             "modem_simulator, run_cvd and webRTC");
      return fail();
    }
    m.qualified_hosts.push_back(std::move(host));
  }

  const json::Value* flags = doc->Find("argv_flags");
  if (flags == nullptr || !r.OnlyKeys(*flags, "argv_flags",
                                      {"modem_simulator", "webRTC"})) {
    r.Fail("argv_flags is required");
    return fail();
  }
  for (const auto& [program, entry] : flags->members()) {
    const json::Value* list = entry.Find("flags");
    if (!r.OnlyKeys(entry, "argv_flags." + program, {"source", "flags"}) ||
        list == nullptr || !list->is_array() || list->items().empty()) {
      r.Fail("argv_flags." + program + ".flags must be a non-empty array");
      return fail();
    }
    auto& set = m.argv_flags[program];
    for (const json::Value& flag : list->items()) {
      if (!flag.is_string() || !IsFlagName(flag.as_string())) {
        r.Fail("argv_flags." + program +
               ".flags must hold flag names without dashes");
        return fail();
      }
      set.insert(flag.as_string());
    }
  }
  if (m.argv_flags.size() != 2) {
    r.Fail("argv_flags must list modem_simulator and webRTC");
    return fail();
  }

  const json::Value* keys = doc->Find("config_keys");
  if (keys == nullptr || !r.OnlyKeys(*keys, "config_keys",
                                     {"modem_simulator", "webRTC",
                                      "dispatcher"})) {
    r.Fail("config_keys is required");
    return fail();
  }
  for (const auto& [reader, list] : keys->members()) {
    if (!list.is_array()) {
      r.Fail("config_keys." + reader + " must be an array");
      return fail();
    }
    auto& out = m.config_keys[reader];
    for (const json::Value& item : list.items()) {
      ConfigKey key;
      if (!r.OnlyKeys(item, "config_keys." + reader + "[]",
                      {"key", "type"}) ||
          !r.String(item.Find("key"), "config_keys[].key", key.key) ||
          !r.String(item.Find("type"), "config_keys[].type", key.type)) {
        return fail();
      }
      if (key.type != "string" && key.type != "integer" &&
          key.type != "unsigned" && key.type != "boolean") {
        r.Fail("config_keys[].type must be string, integer, unsigned or "
               "boolean, not " + key.type);
        return fail();
      }
      out.push_back(std::move(key));
    }
  }
  return m;
}

tl::expected<Manifest, std::string> LoadManifest(const std::string& path) {
  auto text = ReadSmallFile(path, kMaxManifestSize);
  if (!text) {
    return tl::unexpected(path + ": " + text.error() +
                          ". Fix: reinstall cuttlefish-virtuallte, which "
                          "ships this file");
  }
  return ParseManifest(path, *text);
}

tl::expected<void, std::string> CheckArgvFlags(const Manifest& manifest,
                                               const std::string& program,
                                               int argc, char** argv) {
  auto known = manifest.argv_flags.find(program);
  if (known == manifest.argv_flags.end()) {
    return tl::unexpected("the compatibility manifest lists no flags for " +
                          program);
  }
  for (int i = 1; i < argc; ++i) {
    std::string_view arg(argv[i]);
    std::string_view name = arg;
    if (name.substr(0, 2) == "--") {
      name.remove_prefix(2);
    } else if (name.substr(0, 1) == "-") {
      name.remove_prefix(1);
    } else {
      name = {};
    }
    name = name.substr(0, name.find('='));
    if (!IsFlagName(name) || known->second.count(std::string(name)) == 0) {
      std::string list;
      for (const auto& flag : known->second) {
        list += list.empty() ? "" : ", ";
        list += flag;
      }
      return tl::unexpected(
          "argument " + std::to_string(i) + " \"" + std::string(arg) +
          "\" is not a flag that run_cvd " + manifest.upstream_tag +
          " passes to " + program + " (known: " + list +
          "). The host's run_cvd is not the one this cuttlefish-virtuallte "
          "was built for. Fix: install a cuttlefish-base this package was "
          "built against (" + manifest.base_min_version + " to below " +
          manifest.base_below_version +
          "), or a cuttlefish-virtuallte built for this host");
    }
  }
  return {};
}

const json::Value* FindKey(const json::Value& root, const std::string& key,
                           int instance) {
  const json::Value* v = &root;
  size_t start = 0;
  while (v != nullptr) {
    size_t dot = key.find('.', start);
    std::string part = key.substr(start, dot == std::string::npos
                                             ? std::string::npos
                                             : dot - start);
    if (part == "<id>") {
      part = std::to_string(instance);
    }
    v = v->Find(part);
    if (dot == std::string::npos) {
      return v;
    }
    start = dot + 1;
  }
  return nullptr;
}

tl::expected<void, std::string> CheckConfigKeys(const Manifest& manifest,
                                                const std::string& reader,
                                                const json::Value& config,
                                                const std::string& config_path,
                                                int instance) {
  auto keys = manifest.config_keys.find(reader);
  if (keys == manifest.config_keys.end()) {
    return {};
  }
  for (const ConfigKey& key : keys->second) {
    const json::Value* v = FindKey(config, key.key, instance);
    std::string shown = key.key;
    if (size_t at = shown.find("<id>"); at != std::string::npos) {
      shown.replace(at, 4, std::to_string(instance));
    }
    const std::string fix =
        ". The instance configuration was not written by the assemble_cvd "
        "this cuttlefish-virtuallte was built for (" + manifest.upstream_tag +
        "). Fix: install a cuttlefish-base this package was built against (" +
        manifest.base_min_version + " to below " + manifest.base_below_version +
        ") and create the instance again";
    if (v == nullptr) {
      return tl::unexpected(config_path + ": the key " + shown + ", which " +
                            reader + " reads, is missing" + fix);
    }
    bool ok = false;
    if (key.type == "string") {
      ok = v->is_string();
    } else if (key.type == "integer") {
      ok = v->is_integer();
    } else if (key.type == "unsigned") {
      ok = v->is_integer() && v->as_integer() >= 0;
    } else if (key.type == "boolean") {
      ok = v->is_bool();
    }
    if (!ok) {
      return tl::unexpected(config_path + ": the key " + shown + ", which " +
                            reader + " reads, is a " +
                            json::Value::TypeName(v->type()) + ", not a " +
                            key.type + fix);
    }
  }
  return {};
}

std::string HostFingerprint::Describe() const {
  std::string out;
  for (const auto& [name, sum] : sha256) {
    out += out.empty() ? "" : " ";
    out += name + "=" + sum;
  }
  return out;
}

tl::expected<HostFingerprint, std::string> ComputeHostFingerprint(
    const std::string& official_root) {
  HostFingerprint fp;
  for (const char* name : kFingerprintFiles) {
    const std::string path = official_root + "/bin/" + name;
    auto sum = Sha256File(path);
    if (!sum) {
      return tl::unexpected("cannot fingerprint the official host tools: " +
                            sum.error());
    }
    fp.sha256.emplace_back(name, *sum);
  }
  return fp;
}

bool IsQualified(const Manifest& manifest, std::string_view arch,
                 const HostFingerprint& fingerprint) {
  for (const QualifiedHost& host : manifest.qualified_hosts) {
    if (host.arch != arch) {
      continue;
    }
    bool all = true;
    for (const auto& [name, sum] : fingerprint.sha256) {
      auto it = host.sha256.find(name);
      all = all && it != host.sha256.end() && it->second == sum;
    }
    if (all) {
      return true;
    }
  }
  return false;
}

}  // namespace cuttlefish::dispatch
