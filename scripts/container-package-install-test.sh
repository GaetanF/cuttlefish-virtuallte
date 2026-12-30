#!/bin/bash
# Runs inside a plain debian:<release> container as root (see
# scripts/package-install-test.sh). The packages are in /debs (read-only),
# evidence goes to /out. Every check prints "PASS <what>" or "FAIL <what>";
# the exit status is the number of failures.
set -uo pipefail

failures=0
pass() { echo "PASS $*"; }
fail() { echo "FAIL $*"; failures=$((failures + 1)); }
check() {  # check <what> <command...>
  local what=$1
  shift
  if "$@"; then pass "$what"; else fail "$what"; fi
}
give_back() {
  [[ -n "${CFVL_OUT_OWNER:-}" ]] && chown -R "$CFVL_OUT_OWNER" /out
}
trap give_back EXIT
exec > >(tee /out/install-test.log) 2>&1

export DEBIAN_FRONTEND=noninteractive
ours=$(ls /debs/cuttlefish-virtuallte_*.deb)
vlte=$(ls /debs/virtuallte_*.deb)
# apt reads local packages as its own user: give it copies it can read.
cp "$ours" "$vlte" /tmp/
ours=/tmp/$(basename "$ours")
vlte=/tmp/$(basename "$vlte")
chmod 0644 "$ours" "$vlte"

# --- The official packages' repository.
apt-get update -qq
apt-get install -y -qq ca-certificates curl gnupg >/dev/null
install -d -m 0755 /etc/apt/keyrings
curl -fsSL https://us-apt.pkg.dev/doc/repo-signing-key.gpg \
  | gpg --dearmor -o /etc/apt/keyrings/cuttlefish.gpg
echo "deb [signed-by=/etc/apt/keyrings/cuttlefish.gpg]" \
  "https://us-apt.pkg.dev/projects/android-cuttlefish-artifacts" \
  "android-cuttlefish main" > /etc/apt/sources.list.d/cuttlefish.list
apt-get update -qq
cf=$(apt-cache madison cuttlefish-base | awk '$3 ~ /^1\.57\.15/ {print $3; exit}')
[[ -n "$cf" ]] || { fail "cuttlefish-base 1.57.15 is in the repository"; exit 1; }

# --- Installation: the three packages in one apt run.
echo "=== install cuttlefish-base=$cf cuttlefish-user=$cf $(basename "$vlte") $(basename "$ours")"
apt-get install -y "cuttlefish-base=$cf" "cuttlefish-user=$cf" "$vlte" "$ours" \
  > /out/apt-install.log 2>&1
check "apt installs the four packages" test $? -eq 0
sed -n '/^Setting up cuttlefish-virtuallte/,/^Setting up \|^Processing/p' /out/apt-install.log
check "the postinst printed no WARNING (no activation: sync status 0)" \
  bash -c "! grep -q 'cuttlefish-virtuallte: WARNING' /out/apt-install.log"
dpkg-query -W cuttlefish-base cuttlefish-user virtuallte cuttlefish-virtuallte \
  | tee /out/versions.txt
grep '^Depends' <(dpkg-query -s cuttlefish-virtuallte)

verify_all() {  # dpkg -V on the official packages, VirtualLTE's and ours
  local what=$1
  shift
  dpkg -V cuttlefish-base cuttlefish-user virtuallte "$@" > "/out/dpkg-V-$what.txt" 2>&1
  local status=$?
  check "dpkg -V cuttlefish-base cuttlefish-user virtuallte $* ($what): clean" \
    test "$status" -eq 0 -a ! -s "/out/dpkg-V-$what.txt"
  cat "/out/dpkg-V-$what.txt"
}
verify_all installed cuttlefish-virtuallte

prefix=/usr/lib/cuttlefish-virtuallte
for f in $prefix/bin/modem_simulator $prefix/bin/webRTC \
         $prefix/dispatch/modem_simulator $prefix/dispatch/webRTC \
         $prefix/dispatch/cuttlefish-virtuallte-sync \
         $prefix/libexec/cuttlefish-virtuallte-data \
         /usr/bin/cvd-virtuallte /usr/bin/cuttlefish-virtuallte-farm; do
  check "$f is an executable regular file" test -f "$f" -a ! -L "$f" -a -x "$f"
done
check "/usr/sbin/cuttlefish-virtuallte-sync leads to the sync" \
  test "$(readlink -f /usr/sbin/cuttlefish-virtuallte-sync)" = "$prefix/dispatch/cuttlefish-virtuallte-sync"
for f in $prefix/compat/manifest.json \
         /usr/lib/systemd/system/cuttlefish-virtuallte-data.service \
         /usr/lib/systemd/system/cuttlefish-virtuallte-sync.service \
         /usr/lib/systemd/user/cuttlefish-virtuallte-gc.service \
         /usr/lib/systemd/user/cuttlefish-virtuallte-gc.timer \
         /usr/lib/tmpfiles.d/cuttlefish-virtuallte.conf \
         /usr/lib/udev/rules.d/72-cuttlefish-virtuallte.rules \
         /etc/cuttlefish-virtuallte/README \
         /usr/share/doc/cuttlefish-virtuallte/operations.md \
         /usr/share/doc/cuttlefish-virtuallte/webrtc-build-info.txt; do
  check "$f is installed" test -f "$f"
done
missing=$(ldd $prefix/bin/* $prefix/dispatch/* /usr/bin/cvd-virtuallte \
            /usr/bin/cuttlefish-virtuallte-farm 2>&1 | grep 'not found' || true)
check "every library the binaries need is installed${missing:+: $missing}" test -z "$missing"
check "no file of ours in /usr/lib/cuttlefish-common" \
  bash -c "! dpkg -L cuttlefish-virtuallte | grep -q '^/usr/lib/cuttlefish-common'"
check "no diversion by cuttlefish-virtuallte" \
  bash -c "! dpkg-divert --list | grep -q cuttlefish-virtuallte"

gid=$(getent group cuttlefish-virtuallte | cut -d: -f3)
check "the group cuttlefish-virtuallte exists, as a system group (gid $gid)" \
  test -n "$gid" -a "${gid:-1000}" -lt 1000
mode() { stat -c '%a %U:%G' "$1"; }
check "/run/cuttlefish-virtuallte is 1770 root:cuttlefish-virtuallte ($(mode /run/cuttlefish-virtuallte))" \
  test "$(mode /run/cuttlefish-virtuallte)" = "1770 root:cuttlefish-virtuallte"
check "/run/cuttlefish-virtuallte/locks is 755 root:root ($(mode /run/cuttlefish-virtuallte/locks))" \
  test "$(mode /run/cuttlefish-virtuallte/locks)" = "755 root:root"
check "/etc/cuttlefish-virtuallte is 755 root:root ($(mode /etc/cuttlefish-virtuallte))" \
  test "$(mode /etc/cuttlefish-virtuallte)" = "755 root:root"
check "the sync ran at installation (its mutex locks/.sync-exclusive exists)" \
  test -f /run/cuttlefish-virtuallte/locks/.sync-exclusive
check "the sync unit is enabled" \
  test -L /etc/systemd/system/multi-user.target.wants/cuttlefish-virtuallte-sync.service
check "the gc timer is not enabled for users" \
  test ! -e /etc/systemd/user/timers.target.wants/cuttlefish-virtuallte-gc.timer
systemd-analyze verify /usr/lib/systemd/system/cuttlefish-virtuallte-sync.service \
  > /out/analyze-system.txt 2>&1
check "systemd-analyze verify: the sync unit" test $? -eq 0
cat /out/analyze-system.txt
systemd-analyze verify /usr/lib/systemd/system/cuttlefish-virtuallte-data.service \
  > /out/analyze-data.txt 2>&1
check "systemd-analyze verify: the mobile data unit" test $? -eq 0
cat /out/analyze-data.txt
check "the mobile data unit is enabled" \
  test -L /etc/systemd/system/multi-user.target.wants/cuttlefish-virtuallte-data.service
$prefix/libexec/cuttlefish-virtuallte-data 1 > /dev/null 2>&1
check "cuttlefish-virtuallte-data with an argument: usage (64)" test $? -eq 64
check "cvd-virtuallte check (root) succeeds" cvd-virtuallte check
check "cuttlefish-virtuallte-sync (root) succeeds" /usr/sbin/cuttlefish-virtuallte-sync

# --- An invalid activation: the postinst warns and does not fail.
printf 'not an activation\n' > /etc/cuttlefish-virtuallte/instance-1.conf
apt-get install -y --reinstall "$ours" > /out/apt-reinstall-invalid.log 2>&1
check "reinstallation with an invalid activation succeeds" test $? -eq 0
grep 'cuttlefish-virtuallte: WARNING' /out/apt-reinstall-invalid.log
check "... with a WARNING for sync status 1" \
  grep -q 'WARNING: cuttlefish-virtuallte-sync exited with status 1' /out/apt-reinstall-invalid.log
check "the package is configured" \
  test "$(dpkg-query -W -f='${db:Status-Status}' cuttlefish-virtuallte)" = installed
rm /etc/cuttlefish-virtuallte/instance-1.conf
apt-get install -y --reinstall "$ours" > /out/apt-reinstall.log 2>&1
check "reinstallation succeeds, without a WARNING" \
  bash -c "test $? -eq 0 && ! grep -q 'cuttlefish-virtuallte: WARNING' /out/apt-reinstall.log"
verify_all reinstalled cuttlefish-virtuallte

# --- Removal and purge while a VirtualLTE program "runs": a lock file held,
# as a dispatcher holds its instance's, by this shell on descriptor 9.
lock=/run/cuttlefish-virtuallte/locks/instance-9.modem
exec 9> "$lock"
flock --exclusive 9
printf '# kept\n' > /etc/cuttlefish-virtuallte/instance-9.conf
apt-get remove -y cuttlefish-virtuallte > /out/apt-remove.log 2>&1
check "removal succeeds" test $? -eq 0
check "... the prerm says VirtualLTE instances run" \
  grep -q 'NOTE: VirtualLTE instances are running' /out/apt-remove.log
check "... our programs are gone" test ! -e $prefix -a ! -e /usr/bin/cvd-virtuallte
check "... the activation files and the README stay" \
  test -f /etc/cuttlefish-virtuallte/instance-9.conf -a -f /etc/cuttlefish-virtuallte/README
check "... /run/cuttlefish-virtuallte stays" test -d /run/cuttlefish-virtuallte
check "... the package is in state config-files" \
  test "$(dpkg-query -W -f='${db:Status-Status}' cuttlefish-virtuallte)" = config-files
verify_all removed
dpkg --purge cuttlefish-virtuallte > /out/purge-held.log 2>&1
check "purge with a lock held succeeds" test $? -eq 0
cat /out/purge-held.log
check "... with a WARNING" grep -q 'cuttlefish-virtuallte: WARNING: a VirtualLTE instance still runs' /out/purge-held.log
check "... /etc/cuttlefish-virtuallte and /run/cuttlefish-virtuallte stay" \
  test -f /etc/cuttlefish-virtuallte/instance-9.conf -a -d /run/cuttlefish-virtuallte
exec 9>&-

# --- Install again over the leftovers, then remove and purge with nothing
# running.
apt-get install -y "$ours" > /out/apt-install-2.log 2>&1
check "installation over the leftovers succeeds" test $? -eq 0
rm -f /etc/cuttlefish-virtuallte/instance-9.conf
apt-get purge -y cuttlefish-virtuallte > /out/apt-purge.log 2>&1
check "purge succeeds" test $? -eq 0
check "... /etc/cuttlefish-virtuallte is deleted" test ! -e /etc/cuttlefish-virtuallte
check "... /run/cuttlefish-virtuallte is deleted" test ! -e /run/cuttlefish-virtuallte
check "... the unit's enablement is gone" \
  test ! -e /etc/systemd/system/multi-user.target.wants/cuttlefish-virtuallte-sync.service
check "... no file of the package is left" \
  bash -c "! dpkg-query -W cuttlefish-virtuallte 2>/dev/null | grep -q . || test \"\$(dpkg-query -W -f='\${db:Status-Status}' cuttlefish-virtuallte)\" = not-installed"
check "... the group cuttlefish-virtuallte stays" getent group cuttlefish-virtuallte
check "... cuttlefish-base, cuttlefish-user and virtuallte are still installed" \
  bash -c "dpkg-query -W -f='\${db:Status-Status}\n' cuttlefish-base cuttlefish-user virtuallte | grep -vqx installed; test \$? -eq 1"
verify_all purged

echo "failures: $failures"
exit "$failures"
