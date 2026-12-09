#!/usr/bin/env python3
# The package's SBOM, an SPDX 2.3 JSON document (docs/licenses.md, "SBOM").
#
#   sbom.py generate --root <package tree> --src <source tree>
#                    --version <v> --arch <a> --distro <d> --commit <sha>
#                    --webrtc-info <build-info.txt> --webrtc-verified <file>
#                    --created <SOURCE_DATE_EPOCH> > sbom.spdx.json
#   sbom.py check <sbom.spdx.json> <build/webrtc/licenses.txt>
#
# generate (debian/rules, before dh_strip): one package for the .deb, one
# per shipped program, the sources (ours, upstream Cuttlefish and the two
# webRTC patch series), one per repository of build/webrtc/licenses.txt with
# its version and origin from build/webrtc/components.tsv, and the Abseil
# release the modem's CMake build links. Relationships: the .deb CONTAINS
# the programs; webRTC STATIC_LINKs each repository it contains,
# DYNAMIC_LINKs the system ALSA, and the build tools are BUILD_TOOL_OF it;
# the programs whose symbols show Abseil STATIC_LINK it. Deterministic: the
# same inputs give the same bytes.
#
# check (scripts/check-package.sh): the document parses, is SPDX 2.3, its
# references resolve, and it lists every repository of the inventory, the
# contained ones linked into webRTC with a version.
import argparse
import datetime
import hashlib
import json
import os
import re
import subprocess
import sys
import urllib.parse

DOC = "/usr/share/doc/cuttlefish-virtuallte"
UPSTREAM = "https://github.com/google/android-cuttlefish"
TOKENS = {"and": "AND", "or": "OR", "Expat": "MIT", "Libpng-2.0": "libpng-2.0",
          "permissive": "LicenseRef-permissive", "public-domain": "LicenseRef-public-domain",
          "pffft": "LicenseRef-pffft"}
PROGRAMS = ["usr/lib/cuttlefish-virtuallte/bin/webRTC",
            "usr/lib/cuttlefish-virtuallte/bin/modem_simulator",
            "usr/lib/cuttlefish-virtuallte/dispatch/modem_simulator",
            "usr/lib/cuttlefish-virtuallte/dispatch/webRTC",
            "usr/lib/cuttlefish-virtuallte/dispatch/cuttlefish-virtuallte-sync",
            "usr/bin/cuttlefish-virtuallte-farm", "usr/bin/cvd-virtuallte"]


def spdx_id(*parts):
    return "SPDXRef-" + re.sub(r"[^A-Za-z0-9.\-]+", "-", "-".join(parts)).strip("-")


def licence(text):
    text = text.replace("Apache-2.0 with LLVM exception", "Apache-2.0 WITH LLVM-exception")
    return " ".join(TOKENS.get(word, word) for word in text.split())


def package(ident, name, version, location, declared="NOASSERTION", **extra):
    entry = {"SPDXID": ident, "name": name, "versionInfo": version,
             "downloadLocation": location, "filesAnalyzed": False,
             "licenseConcluded": declared, "licenseDeclared": declared,
             "copyrightText": "NOASSERTION"}
    entry.update(extra)
    return entry


def read_table(path, columns):
    rows = []
    for line in open(path):
        if line.strip() and not line.startswith("#"):
            fields = line.rstrip("\n").split("\t" if columns == "tab" else None, 4)
            rows.append(fields)
    return rows


def field(path, name):
    for line in open(path):
        if line.startswith(name + ": "):
            return line[len(name) + 2:].strip()
    sys.exit("sbom: %s has no %s" % (path, name))


def patches(info):
    return [line.split()[::-1] for line in open(info)
            if re.match(r"^  [0-9a-f]{64}  patches/", line)]


def links_abseil(path):
    out = subprocess.run(["nm", "-C", "--defined-only", path], capture_output=True, text=True)
    return "absl::" in out.stdout


def sources(args, info):
    upstream = field(info, "upstream commit")
    series = patches(info)
    out = [package("SPDXRef-Source-cuttlefish-virtuallte", "cuttlefish-virtuallte (source)",
                   args.commit, "NOASSERTION", "Apache-2.0", primaryPackagePurpose="SOURCE",
                   comment="Our sources (src/, the modem, dispatchers, CLI), at this commit.")]
    out.append(package("SPDXRef-Source-android-cuttlefish", "android-cuttlefish",
                       field(info, "upstream tag"), "git+%s@%s" % (UPSTREAM, upstream),
                       "Apache-2.0", primaryPackagePurpose="SOURCE",
                       comment="Upstream Cuttlefish: webRTC's sources, and the subset "
                               "vendored in third_party/cuttlefish for the modem."))
    for name, label in (("webrtc-compat", "compatibility"), ("webrtc", "VirtualLTE")):
        listed = ["%s sha256:%s" % (p, h) for p, h in series if p.startswith("patches/%s/" % name)]
        out.append(package(spdx_id("Source", "patches", name), "patches/%s" % name, args.commit,
                           "NOASSERTION", "Apache-2.0", primaryPackagePurpose="SOURCE",
                           comment="The %s patch series applied to %s, in order: %s"
                                   % (label, field(info, "upstream tag"), "; ".join(listed))))
    return out


def components(src):
    versions = {row[0]: row for row in read_table(os.path.join(src, "build/webrtc/components.tsv"), "tab")}
    out, rels = [], []
    for repo, name, kind, _lintian, why in read_table(os.path.join(src, "build/webrtc/licenses.txt"), "ws"):
        if repo not in versions:
            sys.exit("sbom: %s is not in build/webrtc/components.tsv" % repo)
        _, version, location, checksum, how = versions[repo]
        ident = spdx_id("Bazel", repo)
        extra = {"sourceInfo": how, "comment": "Bazel repository @@%s" % repo}
        if checksum.startswith("sha256:"):
            extra["checksums"] = [{"algorithm": "SHA256", "checksumValue": checksum[7:]}]
        concluded = "NOASSERTION" if kind == "excluded" else licence(why)
        if kind == "excluded":
            extra["comment"] += "; not in the binary: " + why
        else:
            extra["comment"] += "; licence texts: %s/webrtc-licenses/%s/" % (DOC, name)
        out.append(package(ident, name if name != "-" else repo, version, location, concluded, **extra))
        rels.append(relation_for(repo, kind, ident))
    return out, rels


def relation_for(repo, kind, ident):
    webrtc = spdx_id("Program", PROGRAMS[0])
    if kind != "excluded":
        return (webrtc, "STATIC_LINK", ident)
    if "alsa" in repo:
        return (webrtc, "DYNAMIC_LINK", ident)
    return (ident, "BUILD_TOOL_OF", webrtc)


def programs(args, info, verified):
    out, rels = [], []
    for path in PROGRAMS:
        ident = spdx_id("Program", path)
        version = args.version
        comment = "/" + path
        if path == PROGRAMS[0]:
            comment += ("; upstream webRTC %s with patches/webrtc-compat then patches/webrtc, "
                        "GNU build id %s, SHA-256 before stripping %s"
                        % (field(info, "upstream tag"), field(verified, "build_id"),
                           field(verified, "sha256")))
            rels += [(ident, "GENERATED_FROM", "SPDXRef-Source-android-cuttlefish"),
                     (ident, "GENERATED_FROM", spdx_id("Source", "patches", "webrtc-compat")),
                     (ident, "GENERATED_FROM", spdx_id("Source", "patches", "webrtc"))]
        else:
            rels.append((ident, "GENERATED_FROM", "SPDXRef-Source-cuttlefish-virtuallte"))
            if path.endswith("bin/modem_simulator"):
                rels.append((ident, "GENERATED_FROM", "SPDXRef-Source-android-cuttlefish"))
            if links_abseil(os.path.join(args.root, path)):
                rels.append((ident, "STATIC_LINK", "SPDXRef-CMake-abseil-cpp"))
        out.append(package(ident, os.path.basename(path), version, "NOASSERTION",
                           primaryPackagePurpose="APPLICATION", comment=comment))
        rels.append(("SPDXRef-Package-cuttlefish-virtuallte", "CONTAINS", ident))
    return out, rels


def abseil(src):
    tarballs = sorted(f for f in os.listdir(os.path.join(src, "third_party/abseil-cpp"))
                      if f.endswith(".tar.gz"))
    if len(tarballs) != 1:
        sys.exit("sbom: expected one Abseil tarball in third_party/abseil-cpp")
    version = re.match(r"abseil-cpp-(.+)\.tar\.gz$", tarballs[0]).group(1)
    data = open(os.path.join(src, "third_party/abseil-cpp", tarballs[0]), "rb").read()
    return package("SPDXRef-CMake-abseil-cpp", "abseil-cpp", version,
                   "https://github.com/abseil/abseil-cpp/releases/download/%s/%s"
                   % (version, tarballs[0]), "Apache-2.0",
                   checksums=[{"algorithm": "SHA256",
                               "checksumValue": hashlib.sha256(data).hexdigest()}],
                   comment="Vendored as third_party/abseil-cpp/%s, linked statically "
                           "by the CMake build (modem)." % tarballs[0])


def extracted(src, used):
    paragraphs = {}
    for block in open(os.path.join(src, "debian/copyright")).read().split("\n\n"):
        head, _, body = block.partition("\n")
        if head.startswith("License: ") and body:
            paragraphs[head[9:]] = "\n".join(line[1:] for line in body.split("\n"))
    out = []
    for ref in sorted(used):
        name = ref[len("LicenseRef-"):]
        if name not in paragraphs:
            sys.exit("sbom: debian/copyright has no License: %s paragraph" % name)
        out.append({"licenseId": ref, "name": name, "extractedText": paragraphs[name]})
    return out


def generate(args):
    info, verified = args.webrtc_info, args.webrtc_verified
    created = datetime.datetime.fromtimestamp(int(args.created), datetime.timezone.utc)
    deb = package("SPDXRef-Package-cuttlefish-virtuallte", "cuttlefish-virtuallte", args.version,
                  "NOASSERTION", "NOASSERTION", primaryPackagePurpose="INSTALL",
                  externalRefs=[{"referenceCategory": "PACKAGE-MANAGER", "referenceType": "purl",
                                 "referenceLocator": "pkg:deb/debian/cuttlefish-virtuallte@%s"
                                 "?arch=%s&distro=%s" % (urllib.parse.quote(args.version, safe=""),
                                                         args.arch, args.distro)}],
                  comment="Debian %s, %s; built from commit %s" % (args.distro, args.arch, args.commit))
    progs, rels = programs(args, info, verified)
    comps, comp_rels = components(args.src)
    pkgs = [deb] + progs + sources(args, info) + comps + [abseil(args.src)]
    rels = [("SPDXRef-DOCUMENT", "DESCRIBES", deb["SPDXID"])] + rels + comp_rels
    used = {ref for p in pkgs for ref in re.findall(r"LicenseRef-[\w.\-]+", p["licenseConcluded"])}
    doc = {"spdxVersion": "SPDX-2.3", "dataLicense": "CC0-1.0", "SPDXID": "SPDXRef-DOCUMENT",
           "name": "cuttlefish-virtuallte_%s_%s" % (args.version, args.arch),
           "documentNamespace": "https://spdx.org/spdxdocs/cuttlefish-virtuallte-%s-%s-%s-%s"
                                % (args.version, args.distro, args.arch, args.commit),
           "creationInfo": {"created": created.strftime("%Y-%m-%dT%H:%M:%SZ"),
                            "creators": ["Tool: cuttlefish-virtuallte scripts/sbom.py"]},
           "packages": pkgs, "hasExtractedLicensingInfos": extracted(args.src, used),
           "relationships": [{"spdxElementId": a, "relationshipType": t, "relatedSpdxElement": b}
                             for a, t, b in rels]}
    json.dump(doc, sys.stdout, indent=2, ensure_ascii=False, sort_keys=False)
    sys.stdout.write("\n")


def check(path, inventory):
    doc = json.load(open(path))
    problems = check_document(doc)
    if not isinstance(doc.get("packages"), list) or not isinstance(doc.get("relationships"), list):
        return problems + ["packages and relationships must be lists"]
    problems += check_packages(doc)
    if problems:
        return problems
    ids = [p["SPDXID"] for p in doc["packages"]]
    if len(ids) != len(set(ids)):
        problems.append("duplicate SPDXIDs")
    known = set(ids) | {"SPDXRef-DOCUMENT"}
    for rel in doc["relationships"]:
        for end in (rel.get("spdxElementId"), rel.get("relatedSpdxElement")):
            if end not in known:
                problems.append("relationship to undefined %s" % end)
    if problems:
        return problems
    problems += check_describes(doc)
    problems += check_inventory(doc, inventory)
    problems += check_licences(doc)
    return problems


# SPDX 2.3, clause 6: the document creation information every document
# must have.
def check_document(doc):
    problems = []
    for key, value in (("spdxVersion", "SPDX-2.3"), ("dataLicense", "CC0-1.0"),
                       ("SPDXID", "SPDXRef-DOCUMENT")):
        if doc.get(key) != value:
            problems.append("%s is %r, not %r" % (key, doc.get(key), value))
    if not isinstance(doc.get("name"), str) or not doc["name"].strip():
        problems.append("the document has no name")
    namespace = doc.get("documentNamespace")
    if not isinstance(namespace, str) or not re.match(r"[a-z][a-z0-9+.\-]*://[^#\s]+$", namespace):
        problems.append("documentNamespace %r is not an absolute URI without '#'" % (namespace,))
    info = doc.get("creationInfo")
    if not isinstance(info, dict):
        return problems + ["the document has no creationInfo"]
    if not re.match(r"\d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ$", str(info.get("created", ""))):
        problems.append("creationInfo.created %r is not YYYY-MM-DDThh:mm:ssZ" % (info.get("created"),))
    creators = info.get("creators")
    if (not isinstance(creators, list) or not creators
            or not all(re.match(r"(Tool|Person|Organization): \S", str(c)) for c in creators)):
        problems.append("creationInfo.creators %r: one or more Tool:, Person: or Organization:"
                        % (creators,))
    return problems


# SPDX 2.3, clause 7: the package fields every package must have, and
# filesAnalyzed consistent with what a package analysed must carry.
def check_packages(doc):
    problems = []
    for index, pkg in enumerate(doc["packages"]):
        where = pkg.get("SPDXID") or "package %d" % index
        if not re.match(r"SPDXRef-[A-Za-z0-9.\-]+$", str(pkg.get("SPDXID", ""))):
            problems.append("%s: SPDXID %r is not SPDXRef-<idstring>" % (where, pkg.get("SPDXID")))
        if not isinstance(pkg.get("name"), str) or not pkg["name"].strip():
            problems.append("%s has no name" % where)
        location = pkg.get("downloadLocation")
        if not isinstance(location, str) or not location.strip():
            problems.append("%s has no downloadLocation (NONE or NOASSERTION if unknown)" % where)
        # Absent, filesAnalyzed means true, which needs the files' verification code.
        analysed = pkg.get("filesAnalyzed", True)
        if not isinstance(analysed, bool):
            problems.append("%s: filesAnalyzed %r is not a boolean" % (where, analysed))
        elif analysed and "packageVerificationCode" not in pkg:
            problems.append("%s: filesAnalyzed is true (or absent) without packageVerificationCode"
                            % where)
        elif not analysed and ("packageVerificationCode" in pkg or "hasFiles" in pkg):
            problems.append("%s: filesAnalyzed is false but files are given" % where)
    return problems


# The document describes the package: one DESCRIBES from the document, to
# the cuttlefish-virtuallte package.
def check_describes(doc):
    names = {p["SPDXID"]: p.get("name") for p in doc["packages"]}
    described = [r.get("relatedSpdxElement") for r in doc["relationships"]
                 if r.get("spdxElementId") == "SPDXRef-DOCUMENT"
                 and r.get("relationshipType") == "DESCRIBES"]
    if [names.get(d) for d in described] != ["cuttlefish-virtuallte"]:
        return ["the document must DESCRIBE exactly the cuttlefish-virtuallte package, "
                "not %r" % described]
    return []


def check_inventory(doc, inventory):
    problems = []
    by_repo = {}
    for pkg in doc["packages"]:
        found = re.match(r"Bazel repository @@(\S+?);", pkg.get("comment", ""))
        if found:
            by_repo[found.group(1)] = pkg
    linked = {r["relatedSpdxElement"] for r in doc["relationships"]
              if r["relationshipType"] == "STATIC_LINK"}
    for repo, _name, kind, _lintian, _why in read_table(inventory, "ws"):
        pkg = by_repo.get(repo)
        if pkg is None:
            problems.append("inventory entry %s is not in the SBOM" % repo)
        elif kind != "excluded" and (pkg["SPDXID"] not in linked
                                     or pkg["versionInfo"] in ("", "NOASSERTION")):
            problems.append("%s: not linked into webRTC, or no version" % repo)
    extra = set(by_repo) - {row[0] for row in read_table(inventory, "ws")}
    if extra:
        problems.append("repositories not in the inventory: %s" % sorted(extra))
    return problems


def check_licences(doc):
    defined = {e["licenseId"] for e in doc.get("hasExtractedLicensingInfos", [])}
    problems = []
    for pkg in doc["packages"]:
        for ref in re.findall(r"LicenseRef-[\w.\-]+", pkg["licenseConcluded"]):
            if ref not in defined:
                problems.append("%s uses undefined %s" % (pkg["SPDXID"], ref))
    return problems


def main():
    parser = argparse.ArgumentParser()
    sub = parser.add_subparsers(dest="command", required=True)
    gen = sub.add_parser("generate")
    for opt in ("root", "src", "version", "arch", "distro", "commit", "webrtc-info",
                "webrtc-verified", "created"):
        gen.add_argument("--" + opt, required=True)
    chk = sub.add_parser("check")
    chk.add_argument("sbom")
    chk.add_argument("inventory")
    args = parser.parse_args()
    if args.command == "generate":
        generate(args)
        return
    problems = check(args.sbom, args.inventory)
    for problem in problems:
        print("sbom: " + problem, file=sys.stderr)
    sys.exit(1 if problems else 0)


main()
