#!/usr/bin/env python3
# The version and origin of each Bazel repository of webRTC's dependency
# graph, for the SBOM (docs/licenses.md, "SBOM"). Run by
# scripts/container-webrtc-licenses.sh, offline, in the cfvl-webrtc-build
# image, on the Bazel cache a scripts/build-webrtc.sh run left:
#
#   webrtc-components.py <repos.txt> <MODULE.bazel.lock> <base/cvd tree>
#                        <repository cache> <alsa version> > components.tsv
#
# One line per repository of repos.txt, tab-separated:
#
#   <canonical repository> <version> <download location> <checksum> <how>
#
# - Bazel Central Registry modules ("<module>+"): the version whose
#   source.json the lockfile records, and that source.json's URL and
#   integrity, read from the repository cache (content-addressed by the
#   SHA-256 the lockfile pins);
# - repositories of upstream's own repository rules ("+_repo_rules+<name>",
#   "+_repo_rules2+<name>"): the http_archive or git_repository call named
#   <name> in base/cvd's *.MODULE.bazel files (URL and sha256, or remote and
#   commit);
# - the LLVM toolchain repositories: LLVM's version from
#   toolchain/llvm.MODULE.bazel; the system ALSA: the Debian package version;
#   bazel_tools: Bazel's.
#
# Anything it cannot place is an error: a repository the SBOM would list
# without a version or an origin.
import base64
import glob
import json
import os
import re
import sys


def fail(msg):
    sys.exit("webrtc-components: ERROR: " + msg)


def registry(lock, cache, module):
    hashes = lock["registryFileHashes"]
    pat = re.compile(r"^(https://\S+?)/modules/%s/([^/]+)/source\.json$" % re.escape(module))
    found = [(match.group(2), digest, match.group(1)) for url, digest in hashes.items()
             if (match := pat.match(url))]
    if len(found) != 1:
        fail("module %s: %d source.json entries in the lockfile" % (module, len(found)))
    version, sha, registry_url = found[0]
    path = os.path.join(cache, "content_addressable", "sha256", sha, "file")
    try:
        src = json.load(open(path))
    except OSError:
        fail("module %s %s: source.json %s is not in the repository cache" % (module, version, sha))
    url = src.get("url") or (src.get("urls") or [None])[0]
    if not url:
        fail("module %s %s: source.json has no url" % (module, version))
    algo, _, b64 = src.get("integrity", "").partition("-")
    checksum = "%s:%s" % (algo, base64.b64decode(b64).hex()) if b64 else "-"
    how = "Bazel registry module %s %s (%s)" % (module, version, registry_url)
    if src.get("patches"):
        how += ", with the registry's patches"
    return version, url, checksum, how


def calls(tree):
    """name -> (rule, attributes) for every rule call with a name = "..."."""
    out = {}
    for path in sorted(glob.glob(os.path.join(tree, "**", "*.MODULE.bazel"), recursive=True)):
        text = open(path).read()
        constants = dict(re.findall(r'^([A-Z_][A-Z0-9_]*)\s*=\s*"([^"]+)"', text, re.M))
        for call in re.finditer(r"^(\w+)\(\s*\n(.*?)^\)", text, re.S | re.M):
            body = call.group(2)
            named = re.search(r'^\s*(?:name|module_name)\s*=\s*"([^"]+)"', body, re.M)
            if not named:
                continue
            attrs = {}
            for key in ("url", "remote", "commit", "tag", "sha256", "integrity", "strip_prefix"):
                value = re.search(r'^\s*%s\s*=\s*(?:"([^"]+)"|([A-Z_][A-Z0-9_]*)\b)' % key,
                                  body, re.M)
                if value:
                    attrs[key] = value.group(1) or constants.get(value.group(2), "")
            urls = re.search(r'^\s*urls\s*=\s*\[\s*"([^"]+)"', body, re.M)
            if urls:
                attrs["url"] = urls.group(1)
            out.setdefault(named.group(1), []).append(
                (call.group(1), attrs, os.path.relpath(path, tree)))
    return out


def git_origin(attrs):
    rev = attrs.get("commit") or attrs.get("tag")
    location = "git+%s@%s" % (attrs["remote"], rev)
    checksum = "gitCommit:" + attrs["commit"] if "commit" in attrs else "-"
    return attrs.get("tag") or rev, location, checksum


def archive_version(name, where, attrs):
    for text in (attrs.get("strip_prefix", ""), os.path.basename(attrs["url"])):
        found = re.search(r"(\d+(?:[._]\d+)+[a-z0-9.]*?)(?:\.tar\.\w+|\.zip|\.tgz)?$", text)
        if found:
            return found.group(1)
    found = re.search(r"/([0-9a-f]{40})", attrs["url"])
    if found:
        return found.group(1)
    fail("repository rule %s (%s): no version in %s" % (name, where, attrs["url"]))


def archive_checksum(attrs):
    if "sha256" in attrs:
        return "sha256:" + attrs["sha256"]
    if "integrity" in attrs:
        algo, _, encoded = attrs["integrity"].partition("-")
        return "%s:%s" % (algo, base64.b64decode(encoded).hex())
    return "-"


def own_rule(defs, name):
    found = [d for d in defs.get(name, []) if d[0] != "single_version_override"]
    if len(found) != 1:
        fail("repository rule %s: %d definitions in base/cvd/**/*.MODULE.bazel" % (name, len(found)))
    rule, attrs, where = found[0]
    if "remote" in attrs and ("commit" in attrs or "tag" in attrs):
        version, location, checksum = git_origin(attrs)
    elif "url" in attrs:
        version = archive_version(name, where, attrs)
        location, checksum = attrs["url"], archive_checksum(attrs)
    else:
        fail("repository rule %s (%s): neither a url nor a remote with a commit" % (name, where))
    return version, location, checksum, "%s %s in %s" % (rule, name, where)


def component(repo, lock, defs, cache, versions):
    llvm, bazel, alsa = versions
    if rule := re.match(r"^\+_repo_rules\d*\+(.+)$", repo):
        return own_rule(defs, rule.group(1))
    if repo == "toolchains_llvm+":
        return registry(lock, cache, "toolchains_llvm")
    if repo.startswith("toolchains_llvm+"):
        return (llvm, "https://github.com/llvm/llvm-project/releases/tag/llvmorg-" + llvm, "-",
                "LLVM %s, downloaded by toolchains_llvm (toolchain/llvm.MODULE.bazel)" % llvm)
    if repo.endswith("alsa_system+system_alsa"):
        return (alsa, "NOASSERTION", "-", "the build image's Debian libasound2-dev " + alsa)
    if repo == "bazel_tools":
        return (bazel, "https://github.com/bazelbuild/bazel/releases/tag/" + bazel, "-",
                "built into Bazel " + bazel)
    if module := re.match(r"^([A-Za-z0-9_.\-]+)\+$", repo):
        overrides = [d for d in defs.get(module.group(1), [])
                     if d[0] in ("git_override", "archive_override")]
        if overrides:
            return own_rule({module.group(1): overrides}, module.group(1))
        return registry(lock, cache, module.group(1))
    fail("repository %s: unknown kind of repository" % repo)


def main():
    if len(sys.argv) != 6:
        fail("usage: webrtc-components.py <repos.txt> <lockfile> <tree> <repo cache> <alsa version>")
    repos_txt, lockfile, tree, cache, alsa = sys.argv[1:]
    lock = json.load(open(lockfile))
    defs = calls(tree)
    llvm = re.search(r'llvm_version\s*=\s*"([^"]+)"',
                     open(os.path.join(tree, "toolchain", "llvm.MODULE.bazel")).read()).group(1)
    bazel = open(os.path.join(tree, ".bazelversion")).read().strip()
    for line in open(repos_txt):
        repo = line.split()[0]
        row = component(repo, lock, defs, cache, (llvm, bazel, alsa))
        print("\t".join((repo,) + tuple(row)))

main()
