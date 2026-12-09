#!/bin/bash
# Runs inside a plain debian:<release> container as root (see
# scripts/compat-host-check.sh). Packages in /debs (read-only); the tag's
# sources and generated manifest, and the evidence, in /out. Every check
# prints "PASS <what>" or "FAIL <what>", every finding "DIFF <what>"; the
# exit status is the number of failed checks.
set -uo pipefail

failures=0
pass() { echo "PASS $*"; }
fail() { echo "FAIL $*"; failures=$((failures + 1)); }
check() {  # check <what> <command...>
  local what=$1
  shift
  if "$@"; then pass "$what"; else fail "$what"; fi
}
as_alice() {
  runuser -u alice -- env -i PATH=/usr/bin:/bin HOME=/home/alice \
    USER=alice LOGNAME=alice "$@"
}
give_back() {
  [[ -n "${CFVL_OUT_OWNER:-}" ]] && chown -R "$CFVL_OUT_OWNER" /out
}
trap give_back EXIT
exec > >(tee /out/compat-check.log) 2>&1

export DEBIAN_FRONTEND=noninteractive
tag=$CFVL_TAG
common=/usr/lib/cuttlefish-common
prefix=/usr/lib/cuttlefish-virtuallte
mkdir -p /var/cache/cfvl-debs
cp /debs/*.deb /var/cache/cfvl-debs/
chmod 0644 /var/cache/cfvl-debs/*.deb
ours=$(ls /var/cache/cfvl-debs/cuttlefish-virtuallte_*.deb)
vlte=$(ls /var/cache/cfvl-debs/virtuallte_*.deb)

# --- The official packages of the other line.
apt-get update -qq
apt-get install -y -qq ca-certificates curl gnupg procps python3-minimal >/dev/null
install -d -m 0755 /etc/apt/keyrings
curl -fsSL https://us-apt.pkg.dev/doc/repo-signing-key.gpg \
  | gpg --dearmor -o /etc/apt/keyrings/cuttlefish.gpg
for suite in android-cuttlefish "$CFVL_CHANNEL"; do
  echo "deb [signed-by=/etc/apt/keyrings/cuttlefish.gpg]" \
    "https://us-apt.pkg.dev/projects/android-cuttlefish-artifacts" "$suite main"
done | sort -u > /etc/apt/sources.list.d/cuttlefish.list
apt-get update -qq
apt-get install -y "cuttlefish-base=$CFVL_VERSION" "cuttlefish-user=$CFVL_VERSION" \
  "$vlte" > /out/apt-install-official.log 2>&1
check "apt installs cuttlefish-base and cuttlefish-user $CFVL_VERSION ($CFVL_CHANNEL) and virtuallte" \
  test $? -eq 0
dpkg-query -W cuttlefish-base cuttlefish-user virtuallte | tee /out/versions.txt
cvd version > /out/cvd-version.txt 2>&1
head -3 /out/cvd-version.txt

# --- Our Depends must refuse this line.
apt-get install -y "$ours" > /out/apt-refusal.txt 2>&1
status=$?
echo "--- apt-get install $(basename "$ours"): exit $status"
cat /out/apt-refusal.txt
check "apt refuses to install our package" test "$status" -ne 0
check "... naming the cuttlefish-base range" \
  grep -q "Depends: cuttlefish-base (< 1.58~)" /out/apt-refusal.txt
check "... nothing of ours installed" \
  bash -c "! dpkg-query -W -f='\${db:Status-Status}' cuttlefish-virtuallte 2>/dev/null | grep -qx installed"

# --- Forced in: its other dependencies with apt, then dpkg --force-depends.
deps=$(dpkg-deb -f "$ours" Depends | tr ',' '\n' | sed 's/^ *//; s/ *(.*//' \
  | grep -v '^cuttlefish-\|^virtuallte$' | sort -u | tr '\n' ' ')
apt-get install -y $deps > /out/apt-install-deps.log 2>&1
check "apt installs our other dependencies ($deps)" test $? -eq 0
dpkg --force-depends -i "$ours" > /out/dpkg-force.log 2>&1
check "dpkg --force-depends installs our package over $CFVL_VERSION" test $? -eq 0
cat /out/dpkg-force.log | grep -v '^(Reading\|^Selecting\|^Preparing\|^Unpacking'
dpkg -V cuttlefish-base cuttlefish-user virtuallte cuttlefish-virtuallte \
  > /out/dpkg-V-forced.txt 2>&1
status=$?
check "dpkg -V: clean with ours forced in (exit $status)" \
  test "$status" -eq 0 -a ! -s /out/dpkg-V-forced.txt

# --- The four binaries the dispatchers fingerprint, against 1.57.15's.
mkdir -p /tmp/base-1.57.15
(cd /tmp && apt-get download -qq cuttlefish-base=1.57.15 >/dev/null 2>&1) \
  && dpkg-deb -x /tmp/cuttlefish-base_1.57.15_*.deb /tmp/base-1.57.15
{
  printf '%-16s %-64s %s\n' binary "$CFVL_VERSION" 1.57.15
  for b in assemble_cvd modem_simulator run_cvd webRTC; do
    new=$(sha256sum "$common/bin/$b" | cut -d' ' -f1)
    old=$(sha256sum "/tmp/base-1.57.15$common/bin/$b" 2>/dev/null | cut -d' ' -f1)
    printf '%-16s %-64s %s\n' "$b" "$new" "${old:-?}"
  done
} | tee /out/fingerprint.txt
check "the shipped manifest qualifies no host build (qualified_hosts empty)" \
  python3 -I -c "import json,sys; sys.exit(len(json.load(open('$prefix/compat/manifest.json'))['qualified_hosts']))"

# --- argv flags and configuration keys.
python3 -I - "$prefix/compat/manifest.json" "/out/manifest-$tag.json" \
  "/out/src/$tag" /out/src/v1.57.15 <<'EOF' | tee /out/differences.txt
import json, os, re, sys
ours = json.load(open(sys.argv[1]))
new = json.load(open(sys.argv[2]))
src_new, src_old = sys.argv[3], sys.argv[4]
for program in ("modem_simulator", "webRTC"):
    a = set(ours["argv_flags"][program]["flags"])
    b = set(new["argv_flags"][program]["flags"])
    for f in sorted(b - a):
        print(f"DIFF argv {program}: -{f} is new (our dispatcher refuses it)")
    for f in sorted(a - b):
        print(f"DIFF argv {program}: -{f} is no longer passed")
    if a == b:
        print(f"SAME argv {program}: {len(a)} flags")
def literal(d, name):
    text = "".join(open(os.path.join(d, f)).read()
                   for f in ("cuttlefish_config.cpp", "cuttlefish_config_instance.cpp"))
    return f'"{name}"' in text
seen = set()
for reader, keys in ours["config_keys"].items():
    for k in keys:
        name = k["key"].split(".")[-1]
        if name in seen:
            continue
        seen.add(name)
        old, now = literal(src_old, name), literal(src_new, name)
        state = "SAME" if old == now else "DIFF"
        print(f"{state} config key {k['key']} ({k['type']}): "
              f"named in v1.57.15 sources: {old}; in the tag's: {now}")
EOF
# The abstract monitor socket (docs/known-upstream-issues.md): the server
# binds with sizeof(sockaddr_un), the clients connect with the name's length.
{
  echo "fd.cc ($tag): SocketLocalServer(name) bind, MakeAddress length, SocketLocalClient(name):"
  grep -n 'Bind(reinterpret_cast<sockaddr\*>(&addr), sizeof(addr))\|\*len = namelen + offsetof\|MakeAddress(name_str.c_str(), abstract, &addr, &addrlen)' \
    "/out/src/$tag/fd.cc"
} | tee /out/abstract-socket.txt

# --- What the dispatchers do on this host (an activated instance).
getent group kvm >/dev/null || groupadd --system kvm
useradd -m -s /bin/bash -G cvdnetwork,kvm,cuttlefish-virtuallte alice
mkdir -p /dev/cuttlefish-virtuallte
ln -s /dev/null /dev/cuttlefish-virtuallte/deadbeef0001
cvd-virtuallte activate 3 --user=alice \
  --mbim-device=/dev/cuttlefish-virtuallte/deadbeef0001 \
  --audio-device=hw:CARD=VirtualLTE,DEV=0 --allow-unqualified-host \
  > /out/activate.log 2>&1
check "activate 3 (allow_unqualified_host)" test $? -eq 0
pkg=/home/alice/fetched/host_tools
as_alice bash -c "
  set -e
  mkdir -p $pkg/bin $pkg/etc
  for b in run_cvd modem_simulator webRTC assemble_cvd launch_cvd \
           process_sandboxer cvd_internal_start; do
    printf '#!/bin/sh\necho android %s\n' \$b > $pkg/bin/\$b
    chmod 0755 $pkg/bin/\$b
  done
  echo 'symlinks { link_name: \"bin/modem_simulator\" }' \
    > $pkg/etc/debian_substitution_marker
"
# The package's Cuttlefish line (compat/manifest.json): is this host in it?
line=$(python3 -I -c "import json; b=json.load(open('$prefix/compat/manifest.json'))['cuttlefish_base']; print(b['min_version'], b['below_version'])")
read -r line_min line_below <<<"$line"
in_line=0
dpkg --compare-versions "$CFVL_VERSION" ge "$line_min" \
  && dpkg --compare-versions "$CFVL_VERSION" lt "$line_below" && in_line=1
echo "the package's line: >= $line_min, << $line_below; $CFVL_VERSION is $([[ $in_line == 1 ]] && echo within || echo outside)"
# What refuses another line: the words every refusal must carry.
refused_line() {  # refused_line <text>
  grep -qF "cuttlefish-base $CFVL_VERSION is installed, outside" <<<"$1" \
    && grep -qF ">= $line_min, << $line_below" <<<"$1" \
    && grep -qF "allow_unqualified_host does not apply" <<<"$1"
}
cvd-virtuallte check > /out/check.log 2>&1
status=$?
cat /out/check.log
if [[ $in_line == 1 ]]; then
  check "cvd-virtuallte check: within the line" \
    grep -qF "cuttlefish-base $CFVL_VERSION: within the line" /out/check.log
else
  check "cvd-virtuallte check reports the line (exit $status)" \
    bash -c "[[ $status -ne 0 ]] && grep -qF 'cuttlefish-base $CFVL_VERSION is installed, outside' /out/check.log"
fi
farm=$(as_alice cuttlefish-virtuallte-farm create --host-package "$pkg" 2> /out/farm-create.err)
status=$?
cat /out/farm-create.err
echo "farm create on $CFVL_VERSION: exit $status ($farm)"
if [[ $in_line == 0 ]]; then
  check "farm create refuses the line (exit $status)" \
    bash -c "[[ $status -ne 0 ]] && grep -qF 'cuttlefish-base $CFVL_VERSION is installed, outside' /out/farm-create.err && grep -qF 'allow_unqualified_host does not apply' /out/farm-create.err"
  # The dispatchers still need a farm that is not stale for this host, to
  # show their own refusal: made here with a stand-in dpkg-query that names
  # the line's version, then the real one put back. Test only.
  mv /usr/bin/dpkg-query /usr/bin/dpkg-query.real
  printf '#!/bin/sh\nprintf "installed %%s" 1.57.15\n' > /usr/bin/dpkg-query
  chmod 0755 /usr/bin/dpkg-query
  farm=$(as_alice cuttlefish-virtuallte-farm create --host-package "$pkg" 2>> /out/farm-create.err)
  status=$?
  mv /usr/bin/dpkg-query.real /usr/bin/dpkg-query
  check "a farm made for the dispatchers (stand-in dpkg-query, exit $status)" test "$status" -eq 0
  check "... the real dpkg-query put back" \
    bash -c "dpkg-query -W -f='\${Version}' cuttlefish-base | grep -qxF '$CFVL_VERSION'"
fi
if [[ $status -eq 0 ]]; then
  grep -o '"cuttlefish_base_version": "[^"]*"' "$farm/.cfvl/farm.json"
  as_alice mkdir -p /home/alice/rt/instances/cvd-3/logs
  cat > /home/alice/cuttlefish_config.json <<'JSON'
{"root_dir": "/home/alice/rt",
 "instances": {"3": {"modem_simulator_host_id": 1003,
   "ril_ipaddr": "192.168.97.2", "ril_prefixlen": 30,
   "ril_gateway": "192.168.97.1", "ril_dns": "8.8.8.8",
   "enable_audio": true, "enable_modem_simulator": true,
   "modem_simulator_instance_number": 1}}}
JSON
  chown alice: /home/alice/cuttlefish_config.json
  dispatch() {  # dispatch <program> <args...>: the dispatcher's first lines
    local program=$1
    shift
    as_alice env CUTTLEFISH_INSTANCE=3 \
      CUTTLEFISH_CONFIG_FILE=/home/alice/cuttlefish_config.json \
      timeout 5 "$farm/bin/$program" "$@" 2>&1 < /dev/null | head -3 | cut -c1-1000
  }
  # Every flag the tag's run_cvd can pass webRTC that ours does not know:
  # the dispatcher must refuse it before our webRTC runs.
  for f in $(grep -o '^DIFF argv webRTC: -[A-Za-z0-9_]* is new' /out/differences.txt \
             | sed 's/.*: -//; s/ is new//'); do
    out=$(dispatch webRTC "-$f=x")
    echo "webRTC -$f=x: $out"
    if [[ $in_line == 1 ]]; then
      check "the webRTC dispatcher refuses -$f, new in $tag" \
        bash -c "grep -q 'dispatcher: ERROR' <<<\"\$1\" && grep -q -- '$f' <<<\"\$1\"" _ "$out"
    else
      check "the webRTC dispatcher refuses the line, with -$f" refused_line "$out"
    fi
  done
  # The modem, with the flags the tag's run_cvd passes it.
  out=$(dispatch modem_simulator -sim_type=1 -server_fds=0)
  echo "modem_simulator -sim_type=1 -server_fds=0: $out"
  echo "$out" > /out/dispatch-modem.txt
  if [[ $in_line == 0 ]]; then
    check "the modem dispatcher refuses the line (allow_unqualified_host=true)" \
      refused_line "$out"
    check "... and runs no modem" bash -c "! grep -q 'Start modem simulator' /out/dispatch-modem.txt"
  fi
fi
dpkg -V cuttlefish-base cuttlefish-user > /out/dpkg-V-end.txt 2>&1
status=$?
check "dpkg -V cuttlefish-base cuttlefish-user: clean at the end (exit $status)" \
  test "$status" -eq 0 -a ! -s /out/dpkg-V-end.txt

echo "failures: $failures"
exit "$failures"
