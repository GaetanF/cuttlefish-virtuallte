#!/bin/bash
# Checks the cuttlefish-virtuallte package as shipped (docs/packaging.md,
# "Building the package"): the files of the .deb itself, extracted, not the build tree.
#
#   check-package.sh <deb> <dbgsym deb> <source tree> <version> <webRTC build-info.txt>
#
# Every check prints "PASS <what>" or "FAIL <what>"; the exit status is 1
# when one failed.
set -uo pipefail

if [[ $# -ne 5 ]]; then
  echo "usage: $0 <deb> <dbgsym deb> <source tree> <version> <build-info.txt>" >&2
  exit 2
fi
deb=$1
dbgsym=$2
src=$3
version=$4
webrtc_info=$5

failures=0
pass() { echo "PASS $*"; }
fail() { echo "FAIL $*"; failures=$((failures + 1)); }
check() {  # check <what> <command...>
  local what=$1
  shift
  if "$@"; then pass "$what"; else fail "$what"; fi
}

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
dpkg-deb -x "$deb" "$tmp/x"
dpkg-deb -e "$deb" "$tmp/control"
dpkg-deb -x "$dbgsym" "$tmp/dbg"
x=$tmp/x
prefix=usr/lib/cuttlefish-virtuallte

# --- The file list: exactly these, nothing else (no file in another
# package's directory, in particular /usr/lib/cuttlefish-common).
expected=(
  "etc/cuttlefish-virtuallte/README f"
  "$prefix/bin/modem_simulator f"
  "$prefix/bin/webRTC f"
  "$prefix/compat/manifest.json f"
  "$prefix/dispatch/cuttlefish-virtuallte-sync f"
  "$prefix/dispatch/modem_simulator f"
  "$prefix/dispatch/webRTC f"
  "$prefix/libexec/cuttlefish-virtuallte-data f"
  "usr/bin/cuttlefish-virtuallte-farm f"
  "usr/bin/cvd-virtuallte f"
  "usr/sbin/cuttlefish-virtuallte-sync l"
  "usr/lib/systemd/system/cuttlefish-virtuallte-data.service f"
  "usr/lib/systemd/system/cuttlefish-virtuallte-sync.service f"
  "usr/lib/systemd/user/cuttlefish-virtuallte-gc.service f"
  "usr/lib/systemd/user/cuttlefish-virtuallte-gc.timer f"
  "usr/lib/tmpfiles.d/cuttlefish-virtuallte.conf f"
  "usr/lib/udev/rules.d/72-cuttlefish-virtuallte.rules f"
  "usr/share/man/man1/cuttlefish-virtuallte-farm.1.gz f"
  "usr/share/man/man1/cvd-virtuallte.1.gz f"
  "usr/share/man/man8/cuttlefish-virtuallte-data.8.gz f"
  "usr/share/man/man8/cuttlefish-virtuallte-sync.8.gz f"
  "usr/share/lintian/overrides/cuttlefish-virtuallte f"
)
for doc in README.md NOTICE UPSTREAM.md activation.md architecture.md \
           building.md call-audio-state.md installation.md \
           compatibility.md farm.md instance-config-keys.md \
           known-upstream-issues.md operations.md packaging.md \
           sandbox.md webrtc-patch.md licenses.md build-info.txt webrtc-build-info.txt \
           sbom.spdx.json \
           copyright changelog.gz; do
  expected+=("usr/share/doc/cuttlefish-virtuallte/$doc f")
done
# The licence texts of what webRTC links statically, as committed.
expected+=("usr/share/doc/cuttlefish-virtuallte/webrtc-licenses/inventory.txt f")
while IFS= read -r -d '' f; do
  expected+=("usr/share/doc/cuttlefish-virtuallte/webrtc-licenses/${f#"$src/build/webrtc/licenses/"} f")
done < <(find "$src/build/webrtc/licenses" -type f -print0)
printf '%s\n' "${expected[@]}" | sort > "$tmp/expected"
(cd "$x" && find . \( -type f -o -type l \) -printf '%P %y\n' | sort) > "$tmp/actual"
if diff "$tmp/expected" "$tmp/actual" > "$tmp/diff"; then
  pass "the package has exactly the expected files"
else
  fail "the package's files differ from the expected list (< expected, > shipped):"
  cat "$tmp/diff"
fi
check "/usr/sbin/cuttlefish-virtuallte-sync leads to the sync" \
  test "$(readlink "$x/usr/sbin/cuttlefish-virtuallte-sync")" = \
       "../lib/cuttlefish-virtuallte/dispatch/cuttlefish-virtuallte-sync"
check "no file under /usr/lib/cuttlefish-common" \
  test ! -e "$x/usr/lib/cuttlefish-common"
bad_modes=$(cd "$x" && find . -type f -perm /6022 -printf '%P %m\n')
check "no setuid, setgid or group/other-writable file${bad_modes:+: $bad_modes}" \
  test -z "$bad_modes"
check "the binaries are regular files, mode 0755" \
  test "$(cd "$x" && stat -c '%a' $prefix/bin/* $prefix/dispatch/* $prefix/libexec/* usr/bin/* | sort -u)" = 755

# --- The control data.
control=$tmp/control/control
check "version $version" \
  test "$(sed -n 's/^Version: //p' "$control")" = "$version"
for field in Replaces Conflicts Breaks Provides Pre-Depends; do
  check "no $field field" bash -c "! grep -q '^$field:' '$control'"
done
depends=$(sed -n 's/^Depends: //p' "$control")
echo "Depends: $depends"
for dep in "cuttlefish-base (>= 1.57.15~)" "cuttlefish-base (<< 1.58~)" \
           "cuttlefish-user (>= 1.57.15~)" "cuttlefish-user (<< 1.58~)" \
           "virtuallte (>= 0.3.0~)" adduser iproute2 python3 systemd libopus0 libseccomp2; do
  check "Depends names $dep" grep -qF "$dep" <<<"$depends"
done
check "Depends names the ALSA library (libasound2 or libasound2t64)" \
  grep -qE 'libasound2(t64)? ' <<<"$depends"
check "the only conffile is /etc/cuttlefish-virtuallte/README" \
  test "$(cat "$tmp/control/conffiles" 2>/dev/null)" = "/etc/cuttlefish-virtuallte/README"
for script in postinst prerm postrm; do
  check "$script is a valid sh script with set -e" \
    bash -c "sh -n '$tmp/control/$script' && grep -q '^set -e' '$tmp/control/$script'"
done
check "no preinst" test ! -e "$tmp/control/preinst"

# --- The binaries as shipped: the release check (no test seam, only glibc
# dynamic) on the dispatchers, the sync, the farm generator and the CLI.
if cmake -DMODEM="$x/$prefix/dispatch/modem_simulator" \
         -DWEBRTC="$x/$prefix/dispatch/webRTC" \
         -DSYNC="$x/$prefix/dispatch/cuttlefish-virtuallte-sync" \
         -DFARM="$x/usr/bin/cuttlefish-virtuallte-farm" \
         -DCLI="$x/usr/bin/cvd-virtuallte" \
         -P "$src/cmake/check-release-dispatchers.cmake"; then
  pass "release check (cmake/check-release-dispatchers.cmake) on the shipped files"
else
  fail "release check (cmake/check-release-dispatchers.cmake) on the shipped files"
fi
# The modem and webRTC link more than glibc; they must carry no seam either.
for f in "$prefix/bin/modem_simulator" "$prefix/bin/webRTC"; do
  check "$f contains no CFVL_TEST_ string" bash -c "! grep -aq CFVL_TEST_ '$x/$f'"
done

elves=("$prefix/bin/modem_simulator" "$prefix/bin/webRTC"
       "$prefix/dispatch/modem_simulator" "$prefix/dispatch/webRTC"
       "$prefix/dispatch/cuttlefish-virtuallte-sync"
       usr/bin/cuttlefish-virtuallte-farm usr/bin/cvd-virtuallte)
for f in "${elves[@]}"; do
  if readelf -S -W "$x/$f" | grep -qE '\.symtab|\.debug_'; then
    fail "$f is stripped (no .symtab, no .debug_*)"
  else
    pass "$f is stripped (no .symtab, no .debug_*)"
  fi
  id=$(readelf -n "$x/$f" | sed -n 's/^ *Build ID: //p' | head -n 1)
  check "$f has its debug symbols in the dbgsym package (build id $id)" \
    test -n "$id" -a -f "$tmp/dbg/usr/lib/debug/.build-id/${id:0:2}/${id:2}.debug"
done
for f in "$prefix/dispatch/modem_simulator" "$prefix/dispatch/webRTC" \
         usr/bin/cuttlefish-virtuallte-farm usr/bin/cvd-virtuallte; do
  check "$f carries the version $version" grep -aqF "$version" "$x/$f"
done
check "$prefix/bin/webRTC keeps the build id of its build-info.txt" \
  test "$(readelf -n "$x/$prefix/bin/webRTC" | sed -n 's/^ *Build ID: //p')" = \
       "$(sed -n 's/^webRTC build id: //p' "$webrtc_info")"
doc=$x/usr/share/doc/cuttlefish-virtuallte
check "the webRTC licence texts are the committed ones, uncompressed" \
  diff -r -x inventory.txt "$src/build/webrtc/licenses" "$doc/webrtc-licenses"
check "the webRTC licence inventory is the committed one" \
  cmp "$src/build/webrtc/licenses.txt" "$doc/webrtc-licenses/inventory.txt"
# Every component of the inventory has its debian/copyright stanza, with
# the inventory's licence; every manual or auto one has its texts.
missing=
while read -r repo name kind _ licence; do
  [[ -z "$repo" || "$repo" == \#* || "$kind" == excluded ]] && continue
  if ! awk -v f="Files: build/webrtc/licenses/$name/*" -v l="License: $licence" \
      '$0 == f {in_=1; next} in_ && /^License:/ {ok = ($0 == l); exit} END {exit !ok}' \
      "$doc/copyright"; then
    missing+=" $name"
  fi
  [[ -n "$(ls -A "$doc/webrtc-licenses/$name" 2>/dev/null)" ]] || missing+=" $name(texts)"
done < "$src/build/webrtc/licenses.txt"
check "debian/copyright has a stanza, with its licence, for every webRTC component${missing:+ (missing:$missing)}" \
  test -z "$missing"
check "webrtc-build-info.txt records the upstream commit and the build id" \
  bash -c "grep -q '^upstream commit: [0-9a-f]\{40\}' '$doc/webrtc-build-info.txt' && grep -q '^artefact build_id: [0-9a-f]\{40\}' '$doc/webrtc-build-info.txt'"
check "webrtc-build-info.txt records the official upstream URL" \
  grep -qx 'upstream: https://github.com/google/android-cuttlefish' "$doc/webrtc-build-info.txt"

# --- The SBOM (SPDX 2.3, docs/licenses.md): it parses, its references
# resolve, it lists every repository of the inventory (the contained ones
# linked into webRTC, with a version), and it describes this package.
sbom=$doc/sbom.spdx.json
check "the SBOM is SPDX 2.3 and lists every webRTC inventory entry" \
  python3 -I "$src/scripts/sbom.py" check "$sbom" "$src/build/webrtc/licenses.txt"
# Negative controls: each required field or relation removed or broken, the
# check must fail.
sbom_bad=$(mktemp -d)
for mutation in \
  'del d["name"]' \
  'd["documentNamespace"] = "spdx-doc#1"' \
  'del d["creationInfo"]["created"]' \
  'd["creationInfo"]["creators"] = []' \
  'd["dataLicense"] = "MIT"' \
  'd["relationships"] = [r for r in d["relationships"] if r["relationshipType"] != "DESCRIBES"]' \
  'd["relationships"].append({"spdxElementId": "SPDXRef-DOCUMENT", "relationshipType": "DESCRIBES", "relatedSpdxElement": d["packages"][1]["SPDXID"]})' \
  'd["packages"][1]["SPDXID"] = "Package-1"' \
  'del d["packages"][1]["name"]' \
  'del d["packages"][1]["downloadLocation"]' \
  'del d["packages"][1]["filesAnalyzed"]' \
  'd["packages"][1]["filesAnalyzed"] = True' \
  'd["packages"][1]["hasFiles"] = ["SPDXRef-File-x"]' \
  'd["relationships"].append({"spdxElementId": "SPDXRef-DOCUMENT", "relationshipType": "DESCRIBES"})'; do
  python3 -I -c 'import json, sys
d = json.load(open(sys.argv[1]))
exec(sys.argv[2])
json.dump(d, open(sys.argv[3], "w"))' "$sbom" "$mutation" "$sbom_bad/sbom.json"
  # Refused with a message: a nonzero exit, and no Python traceback.
  check "the SBOM check refuses: $mutation" \
    bash -c 'out=$(python3 -I "$1" check "$2" "$3" 2>&1) && exit 1
             ! grep -q Traceback <<<"$out"' _ \
    "$src/scripts/sbom.py" "$sbom_bad/sbom.json" "$src/build/webrtc/licenses.txt"
done
rm -rf "$sbom_bad"
check "the SBOM describes this package's version and architecture" \
  python3 -I -c 'import json, sys
d = json.load(open(sys.argv[1]))
p = [p for p in d["packages"] if p["SPDXID"] == "SPDXRef-Package-cuttlefish-virtuallte"][0]
assert p["versionInfo"] == sys.argv[2], p["versionInfo"]
assert ("arch=%s&" % sys.argv[3]) in p["externalRefs"][0]["referenceLocator"]' \
  "$sbom" "$version" "$(dpkg-deb -f "$deb" Architecture)"
check "the SBOM links the modem's Abseil and names our source commit" \
  python3 -I -c 'import json, sys
d = json.load(open(sys.argv[1]))
r = {(x["spdxElementId"], x["relatedSpdxElement"]) for x in d["relationships"]}
assert ("SPDXRef-Program-usr-lib-cuttlefish-virtuallte-bin-modem-simulator", "SPDXRef-CMake-abseil-cpp") in r
s = [p for p in d["packages"] if p["SPDXID"] == "SPDXRef-Source-cuttlefish-virtuallte"][0]
import re
assert re.match("[0-9a-f]{40}", s["versionInfo"]), s["versionInfo"]' "$sbom"

# --- The compatibility manifest: filled from the pinned upstream, no host
# qualified.
manifest=$x/$prefix/compat/manifest.json
check "the manifest pins v1.57.15 (de4c8b9)" \
  bash -c "grep -q '\"tag\": \"v1.57.15\"' '$manifest' && grep -q '\"commit\": \"de4c8b9' '$manifest'"
check "the manifest's range is >= 1.57.15~, << 1.58~" \
  bash -c "grep -q '\"min_version\": \"1.57.15~\"' '$manifest' && grep -q '\"below_version\": \"1.58~\"' '$manifest'"
check "the manifest's qualified host list is empty" \
  grep -q '"qualified_hosts": \[\]' "$manifest"
check "the manifest has no unfilled @placeholder@" bash -c "! grep -q '@[A-Z_]*@' '$manifest'"

# --- The installed units and configuration name the installed paths.
check "the sync unit runs the installed sync" \
  grep -q "^ExecStart=/$prefix/dispatch/cuttlefish-virtuallte-sync\$" \
    "$x/usr/lib/systemd/system/cuttlefish-virtuallte-sync.service"
check "the mobile data unit runs the installed program" \
  grep -q "^ExecStart=/$prefix/libexec/cuttlefish-virtuallte-data\$" \
    "$x/usr/lib/systemd/system/cuttlefish-virtuallte-data.service"
check "the gc unit runs the installed CLI" \
  grep -q '^ExecStart=/usr/bin/cvd-virtuallte gc$' \
    "$x/usr/lib/systemd/user/cuttlefish-virtuallte-gc.service"
check "the units' Documentation= file is shipped uncompressed" \
  test -f "$doc/operations.md"

if [[ $failures -ne 0 ]]; then
  echo "check-package: $failures check(s) failed"
  exit 1
fi
echo "check-package: all checks passed"
