#!/bin/bash
# Runs inside a plain debian:<release> container as root (see
# scripts/cli-integration.sh). Release binaries in /build, the package's
# files in /packaging (read-only), evidence in /out. Every check prints
# "PASS <what>" or "FAIL <what>"; the exit status is the number of failures.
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

exec > >(tee /out/integration.log) 2>&1

export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq ca-certificates curl gnupg systemd >/dev/null
install -d -m 0755 /etc/apt/keyrings
curl -fsSL https://us-apt.pkg.dev/doc/repo-signing-key.gpg \
  | gpg --dearmor -o /etc/apt/keyrings/cuttlefish.gpg
echo "deb [signed-by=/etc/apt/keyrings/cuttlefish.gpg]" \
  "https://us-apt.pkg.dev/projects/android-cuttlefish-artifacts" \
  "android-cuttlefish main" > /etc/apt/sources.list.d/cuttlefish.list
apt-get update -qq
version=$(apt-cache madison cuttlefish-base | awk '$3 ~ /^1\.57\.15/ {print $3; exit}')
[[ -n "$version" ]] || { fail "cuttlefish-base 1.57.15 is in the repository"; exit 1; }
apt-get install -y -qq "cuttlefish-base=$version" "cuttlefish-user=$version" \
  > /out/apt-install.log 2>&1 \
  || { fail "install cuttlefish-base and cuttlefish-user $version"; tail -40 /out/apt-install.log; exit 1; }
dpkg-query -W cuttlefish-base cuttlefish-user | tee /out/official-versions.txt
dpkg -V cuttlefish-base cuttlefish-user > /out/dpkg-V-baseline.txt 2>&1

# --- Our files, as the package installs them; the group, as its postinst
# makes it; the runtime directories, from its tmpfiles.d entry.
prefix=/usr/lib/cuttlefish-virtuallte
install -d -m 0755 "$prefix/dispatch" "$prefix/bin" "$prefix/compat" \
  /etc/cuttlefish-virtuallte
install -m 0644 /build/compat/manifest.json "$prefix/compat/"
install -m 0755 /build/dispatch/modem_simulator /build/dispatch/webRTC \
  /build/dispatch/cuttlefish-virtuallte-sync "$prefix/dispatch/"
for p in modem_simulator webRTC; do
  printf '#!/bin/sh\necho "our %s"\n' "$p" > "$prefix/bin/$p"
  chmod 0755 "$prefix/bin/$p"
done
install -m 0755 /build/farm/cuttlefish-virtuallte-farm /usr/bin/
install -m 0755 /build/cli/cvd-virtuallte /usr/bin/
addgroup --system cuttlefish-virtuallte >/dev/null
systemd-tmpfiles --create /packaging/tmpfiles.d/cuttlefish-virtuallte.conf
check "tmpfiles: /run/cuttlefish-virtuallte root:cuttlefish-virtuallte 1770" \
  test "$(stat -c '%U:%G %a' /run/cuttlefish-virtuallte)" = "root:cuttlefish-virtuallte 1770"
check "tmpfiles: locks/ root:root 0755" \
  test "$(stat -c '%U:%G %a' /run/cuttlefish-virtuallte/locks)" = "root:root 755"
getent group kvm >/dev/null || groupadd --system kvm
useradd -m -s /bin/bash -G cvdnetwork,kvm,cuttlefish-virtuallte alice
mkdir -p /dev/cuttlefish-virtuallte
ln -s /dev/null /dev/cuttlefish-virtuallte/deadbeef0001

# --- A host package (stand-ins; cvd_internal_start logs its arguments) and
# an images directory, the user's.
tools=/home/alice/fetched/host
images=/home/alice/fetched/images
as_alice bash -c "
  set -e
  mkdir -p $tools/bin $tools/etc $images
  for b in run_cvd modem_simulator webRTC assemble_cvd launch_cvd \
           process_sandboxer stop_cvd cvd_internal_stop cvd_internal_status; do
    printf '#!/bin/sh\necho android %s\n' \$b > $tools/bin/\$b
    chmod 0755 $tools/bin/\$b
  done
  printf '#!/bin/sh\necho \"\$*\" >> /home/alice/cvd_internal_start.args\n' \
    > $tools/bin/cvd_internal_start
  chmod 0755 $tools/bin/cvd_internal_start
  echo 'symlinks { link_name: \"bin/modem_simulator\" }' \
    > $tools/etc/debian_substitution_marker
  # What cvd fetch --host_package_build=... --target_directory=$tools writes
  # besides the host package (fetch_cvd.cc, target_directories.cc).
  echo '{\"cvd_files\": {}}' > $tools/fetcher_config.json
  echo 'fetch log' > $tools/fetch.log
  mkdir -m 0777 $tools/otatools $tools/test_suites
"

# --- The administrator.
out=$(as_alice cvd-virtuallte activate 3 --user=alice \
  --mbim-device=/dev/cuttlefish-virtuallte/deadbeef0001 \
  --audio-device=hw:CARD=VirtualLTE,DEV=0 2>&1)
check "activate refuses a user (exit 5)" test $? = 5
cvd-virtuallte activate 3 --user=alice \
  --mbim-device=/dev/cuttlefish-virtuallte/deadbeef0001 \
  --audio-device=hw:CARD=VirtualLTE,DEV=0 --allow-unqualified-host
check "activate as root" test $? = 0
check "the activation is root:root 0644" \
  test "$(stat -c '%U:%G %a' /etc/cuttlefish-virtuallte/instance-3.conf)" = "root:root 644"
check "the lock files are root:cuttlefish-virtuallte 0640" \
  test "$(stat -c '%U:%G %a' /run/cuttlefish-virtuallte/locks/instance-3.modem)" = "root:cuttlefish-virtuallte 640"
cvd-virtuallte check > /out/check.log 2>&1
check "check as root" test $? = 0
check "... cuttlefish-base $version within the package's line" \
  grep -qF "cuttlefish-base $version: within the line >= 1.57.15~, << 1.58~" /out/check.log

# --- The user.
cvd-virtuallte create 3 --host-tools=$tools --product-path=$images >/dev/null 2>&1
check "create refuses root (exit 5)" test $? = 5
out=$(as_alice cvd-virtuallte create 3 --host-tools=$tools \
  --product-path=$images --nostart 2>&1)
status=$?
echo "$out"
check "create --nostart with the real cvd" test "$status" = 0
farm=$(readlink -f /var/tmp/cvd/$(id -u alice)/*/artifacts/host_tools)
check "the group's host tools are a farm" test -f "$farm/.cfvl/farm.json"
check "the farm leaves out what cvd fetch added" \
  test ! -e "$farm/fetcher_config.json" -a ! -e "$farm/fetch.log" -a ! -e "$farm/otatools"
as_alice cvd-virtuallte create 4 --host-tools='~/fetched/host' \
  --product-path=$images --nostart > /out/create-tilde.log 2>&1
check "a literal ~ is refused (exit 1)" test $? = 1
check "... saying to use \$HOME" grep -q 'HOME' /out/create-tilde.log
as_alice cvd fleet > /out/fleet.json 2>/out/fleet.err
check "cvd fleet names the group virtuallte_3" \
  grep -q '"group_name" : "virtuallte_3"' /out/fleet.json
check "cvd fleet gives instance 3 (cuttlefish_runtime.3, never started)" \
  grep -q 'cuttlefish_runtime.3"' /out/fleet.json
check "cvd's instance lock 3 is in use" \
  test "$(head -c1 /var/tmp/cvd/lock/local-instance-3.lock)" = I
as_alice cvd-virtuallte status > /out/status.log 2>&1
status=$?
cat /out/status.log
check "status exits 0" test "$status" = 0
check "status finds the group's farm" grep -q "farm: $farm" /out/status.log
check "status: farm verified" grep -q "farm verified" /out/status.log
check "status: activation synced" grep -q "synced" /out/status.log
as_alice cvd-virtuallte create 3 --host-tools=$tools \
  --product-path=$images --nostart > /out/create-again.log 2>&1
check "a second create is refused (exit 1)" test $? = 1
check "... naming the group" grep -q "already has group virtuallte_3" /out/create-again.log

# The administrator cannot change the activation of a group's instance
# while a process of it runs; a stopped group is only a note.
out=$(cvd-virtuallte activate 3 --user=alice \
  --mbim-device=/dev/cuttlefish-virtuallte/deadbeef0001 \
  --audio-device=hw:CARD=VirtualLTE,DEV=0 --allow-unqualified-host 2>&1)
status=$?
echo "$out" > /out/activate-stopped.log
check "activate with a stopped group: done" test "$status" = 0
check "... with a note" grep -q "belongs to a cvd group" /out/activate-stopped.log
(exec -a run_cvd env CUTTLEFISH_INSTANCE=3 sleep 30) &
sleeper=$!
sleep 0.5
out=$(cvd-virtuallte deactivate 3 2>&1)
status=$?
echo "$out" > /out/deactivate-running.log
check "deactivate refused while a process of instance 3 runs (exit 2)" \
  test "$status" = 2
check "... naming it" grep -q "pid $sleeper" /out/deactivate-running.log
kill "$sleeper"; wait "$sleeper" 2>/dev/null

# Start: the farm verifies, then the real cvd start runs (and fails: no
# images here, so the official assemble_cvd stops).
out=$(as_alice cvd-virtuallte start 3 --cpus=2 2>&1)
status=$?
echo "$out" > /out/start.log
check "start passed the farm check and ran cvd start" \
  grep -q "assemble_cvd" /out/start.log
check "start reports cvd's failure (exit 1), and stops nothing" \
  test "$status" = 1
check "... with the cause" grep -q "cvd start failed (exit 255" /out/start.log
as_alice cvd reset -y > /out/cvd-reset.log 2>&1

# A host package without the substitution marker keeps its own
# cvd_internal_start in the farm: the stand-in logs what cvd start passes.
as_alice mv $tools/etc/debian_substitution_marker /home/alice/marker.saved
as_alice cvd-virtuallte create 3 --host-tools=$tools \
  --product-path=$images --nostart > /out/create-nomarker.log 2>&1
check "create from a host package without the marker" test $? = 0
as_alice cvd-virtuallte start 3 --cpus=2 > /out/start-nomarker.log 2>&1
echo "start without the marker: exit $?"
cat /home/alice/cvd_internal_start.args 2>/dev/null
check "cvd start passed --enable_audio=true --modem_simulator_count=1 --cpus=2" \
  grep -q -- "--enable_audio=true --modem_simulator_count=1 --cpus=2" \
  /home/alice/cvd_internal_start.args
check "... and instance 3, as a daemon" \
  grep -q -- "--daemon=true.*--base_instance_num=3" \
  /home/alice/cvd_internal_start.args
as_alice cvd reset -y >> /out/cvd-reset.log 2>&1
as_alice mv /home/alice/marker.saved $tools/etc/debian_substitution_marker

# A cuttlefish-base reinstall makes the farm stale: start refreshes the
# farm of the stopped group in place, then runs cvd start (which fails
# here, as above: no images).
out=$(as_alice cvd-virtuallte create 3 --host-tools=$tools \
  --product-path=$images --nostart 2>&1)
check "create again after cvd reset" test $? = 0
apt-get install -y -qq --reinstall "cuttlefish-base=$version" >/dev/null 2>&1
rm -f /home/alice/cvd_internal_start.args
out=$(as_alice cvd-virtuallte start 3 2>&1)
status=$?
echo "$out"
echo "$out" > /out/stale.log
stale_farm=$(readlink -f /var/tmp/cvd/"$(id -u alice)"/*/artifacts/host_tools)
check "start refreshes the stale farm of the stopped group" \
  grep -q "refreshed the farm $stale_farm of group virtuallte_3" /out/stale.log
check "... which then verifies, at the same path" \
  as_alice cuttlefish-virtuallte-farm verify "$stale_farm"
check "... then runs cvd start (assemble_cvd reached; exit $status)" \
  bash -c "grep -q assemble_cvd /out/stale.log && test '$status' = 1"

# remove, then gc removes the farm no group uses.
out=$(as_alice cvd-virtuallte remove 3 2>&1)
status=$?
echo "$out"
check "remove" test "$status" = 0
check "remove ran gc, which removed the farm" test ! -e "$farm"
as_alice cvd fleet > /out/fleet-after.json 2>/dev/null
check "cvd fleet: no group left" grep -q '"groups" : \[\]' /out/fleet-after.json

cvd-virtuallte deactivate 3
check "deactivate" test $? = 0
check "the lock files are gone" \
  test ! -e /run/cuttlefish-virtuallte/locks/instance-3.modem
dpkg -V cuttlefish-base cuttlefish-user > /out/dpkg-V-final.txt 2>&1
check "dpkg -V is clean" test ! -s /out/dpkg-V-final.txt

echo "failures: $failures"
exit "$failures"
