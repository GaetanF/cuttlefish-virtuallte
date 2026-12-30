#!/bin/bash
# Runs inside the cfvl-systemd:<release> container, systemd being PID 1 (see
# scripts/lifecycle-test.sh), as root, one phase per call:
#
#   install    official packages, VirtualLTE's, ours; the systemd path of the
#              postinst; an activation and a user's group
#   boot       after the container's restart: tmpfiles.d and the sync at boot
#   lifecycle  upgrade, rollback, upgrade with an instance running, remove
#              and purge with and without it, reinstall after purge
#
# Packages in /debs (read-only), evidence in /out. Every check prints
# "PASS <what>" or "FAIL <what>", every step "CELL <step>: PASS|FAIL"; the
# exit status is the phase's number of failed checks. State between phases
# is kept in /var/lib/cfvl-lifecycle.
set -uo pipefail

phase=${1:?phase}
state=/var/lib/cfvl-lifecycle
mkdir -p "$state"
exec > >(tee "/out/phase-$phase.log") 2>&1
tee_pid=$!

failures=0
step_failures=0
step=
pass() { echo "PASS $*"; }
fail() { echo "FAIL $*"; failures=$((failures + 1)); }
check() {  # check <what> <command...>
  local what=$1
  shift
  if "$@"; then pass "$what"; else fail "$what"; fi
}
step() {  # step <name>: ends the previous step, starts this one
  end_step
  step=$1
  step_failures=$failures
  echo
  echo "=== $step"
}
end_step() {
  if [[ -n "$step" ]]; then
    if [[ $failures -eq $step_failures ]]; then
      echo "CELL $step: PASS"
    else
      echo "CELL $step: FAIL ($((failures - step_failures)))"
    fi
  fi
  step=
}
give_back() {
  [[ -n "${CFVL_OUT_OWNER:-}" ]] && chown -R "$CFVL_OUT_OWNER" /out
}
finish() {
  end_step
  echo "phase $phase: failures: $failures"
  give_back
  exec >&- 2>&-
  wait "$tee_pid"
  exit "$failures"
}
as_alice() {
  runuser -u alice -- env -i PATH=/usr/bin:/bin HOME=/home/alice \
    USER=alice LOGNAME=alice "$@"
}

export DEBIAN_FRONTEND=noninteractive
UNIT=cuttlefish-virtuallte-sync.service
DATA=cuttlefish-virtuallte-data.service
prefix=/usr/lib/cuttlefish-virtuallte
# apt reads local packages as its own user: copies it can read.
mkdir -p /var/cache/cfvl-debs
for f in /debs/*.deb /debs/upgrade/*.deb; do
  cp "$f" /var/cache/cfvl-debs/
done
chmod 0644 /var/cache/cfvl-debs/*.deb
ours=/var/cache/cfvl-debs/$(basename /debs/cuttlefish-virtuallte_*.deb)
upgrade=/var/cache/cfvl-debs/$(basename /debs/upgrade/*.deb)
vlte=$(ls /var/cache/cfvl-debs/virtuallte_*.deb)

# --- Common checks.

verify_all() {  # verify_all <what> [cuttlefish-virtuallte]: dpkg -V
  local what=$1
  shift
  dpkg -V cuttlefish-base cuttlefish-user virtuallte "$@" > "/out/dpkg-V-$what.txt" 2>&1
  local status=$?
  check "dpkg -V cuttlefish-base cuttlefish-user virtuallte $* ($what): clean" \
    test "$status" -eq 0 -a ! -s "/out/dpkg-V-$what.txt"
  cat "/out/dpkg-V-$what.txt"
}
elfs_of() {  # the ELF files a package installed
  dpkg -L "$1" | while IFS= read -r f; do
    [[ -f "$f" && ! -L "$f" ]] || continue
    [[ "$(head -c4 "$f" | od -An -c | tr -d ' ')" == '177ELF' ]] && echo "$f"
  done
}
ldd_all() {  # ldd_all <what>: every ELF of ours and VirtualLTE's resolves
  local what=$1 f missing=0 count=0
  : > "/out/ldd-$what.txt"
  for pkg in cuttlefish-virtuallte virtuallte; do
    while IFS= read -r f; do
      count=$((count + 1))
      { echo "== $f"; ldd "$f" 2>&1; } >> "/out/ldd-$what.txt"
    done < <(elfs_of "$pkg")
  done
  missing=$(grep -c 'not found' "/out/ldd-$what.txt")
  check "ldd: $count ELF files of cuttlefish-virtuallte and virtuallte, no library missing ($what)" \
    test "$missing" -eq 0 -a "$count" -gt 0
}
pkg_status() { dpkg-query -W -f='${db:Status-Status}' "$1" 2>/dev/null; }
pkg_version() { dpkg-query -W -f='${Version}' "$1" 2>/dev/null; }
unit_prop() { systemctl show --property="$1" --value "$UNIT"; }
# The mobile data service: "<enabled state> <active state> <main pid>".
data_state() {
  echo "$(systemctl is-enabled "$DATA" 2>&1) $(systemctl is-active "$DATA")" \
       "$(systemctl show -p MainPID --value "$DATA")"
}
check_data_runs() {  # check_data_runs <when>
  # Type=exec: a program that ends at once would show only a moment later.
  sleep 1
  local state
  state=$(data_state)
  check "the mobile data service is enabled and runs, $1 ($state)" \
    bash -c "[[ '$state' =~ ^enabled\ active\ [1-9] ]]"
}
mode() { stat -c '%a %U:%G' "$1"; }
check_run_dirs() {
  check "/run/cuttlefish-virtuallte is 1770 root:cuttlefish-virtuallte ($(mode /run/cuttlefish-virtuallte 2>&1))" \
    test "$(mode /run/cuttlefish-virtuallte 2>&1)" = "1770 root:cuttlefish-virtuallte"
  check "/run/cuttlefish-virtuallte/locks is 755 root:root ($(mode /run/cuttlefish-virtuallte/locks 2>&1))" \
    test "$(mode /run/cuttlefish-virtuallte/locks 2>&1)" = "755 root:root"
}
# The unit ran during the last apt run: its start time moved.
unit_ran_since() { [[ "$(unit_prop ExecMainStartTimestampMonotonic)" != "$1" ]]; }
apt_ours() {  # apt_ours <log> <apt-get install args...>
  local log=$1
  shift
  apt-get install -y "$@" > "$log" 2>&1
  local status=$?
  sed -n '/^Setting up cuttlefish-virtuallte/,/^Setting up \|^Processing/p' "$log"
  return "$status"
}
no_warning() { ! grep -q 'cuttlefish-virtuallte: WARNING' "$1"; }
# Files outside the package database, users' homes and caches: names, types,
# modes, owners. Compared before the package's first installation and after
# its purge (what piuparts checks).
snapshot() {
  find / -xdev \( -path /proc -o -path /sys -o -path /dev -o -path /run \
    -o -path /tmp -o -path /var/tmp -o -path /home -o -path /root \
    -o -path /var/log -o -path /var/cache -o -path /var/lib/apt \
    -o -path /var/lib/dpkg -o -path /out -o -path /debs -o -path "$state" \) \
    -prune -o -printf '%p %y %m %u:%g\n' | sort
}

# A running VirtualLTE instance, as run_cvd starts its modem: the farm's
# bin/modem_simulator (our dispatcher) with a listening socket as
# -server_fds, CUTTLEFISH_INSTANCE and CUTTLEFISH_CONFIG_FILE. The
# dispatcher checks the activation, takes the instance's lock files and
# executes our modem, which keeps them. The MBIM device is a stand-in
# (/dev/null), so the modem serves nothing, but it runs.
launcher='
import os, socket, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.bind("\0cfvl-lifecycle-modem-3")
s.listen()
os.set_inheritable(s.fileno(), True)
os.execv(sys.argv[1], [sys.argv[1], "-server_fds=%d" % s.fileno(), "-sim_type=1"])
'
modem_device() {  # /dev is new after a restart
  mkdir -p /dev/cuttlefish-virtuallte
  ln -sfn /dev/null /dev/cuttlefish-virtuallte/deadbeef0001
}
# The dispatcher checks its files (0.6 to 0.7 s on an x86 host without SHA
# instructions) before it executes the modem, in the same process and under
# the same name: the instance has started when that process runs our modem.
# One that does not within start_limit seconds is a failure, said on stderr,
# with no pid on stdout.
start_limit=15
start_instance() {  # start_instance <log>: the modem's pid on stdout
  local log=$1 farm pid='' exe='' end
  modem_device
  farm=$(cat "$state/farm")
  as_alice mkdir -p /home/alice/rt/instances/cvd-3/logs
  runuser -u alice -- env -i PATH=/usr/bin:/bin HOME=/home/alice USER=alice \
    LOGNAME=alice CUTTLEFISH_INSTANCE=3 \
    CUTTLEFISH_CONFIG_FILE=/home/alice/cuttlefish_config.json \
    setsid python3 -c "$launcher" "$farm/bin/modem_simulator" \
    > "$log" 2>&1 < /dev/null &
  end=$((SECONDS + start_limit))
  while ((SECONDS < end)); do
    if pid=$(pgrep -u alice -x modem_simulator); then
      exe=$(readlink "/proc/$pid/exe" || true)
      if [[ "$exe" == "$prefix/bin/modem_simulator" ]]; then
        echo "$pid"
        return 0
      fi
    fi
    sleep 0.1
  done
  echo "the modem did not start within $start_limit s: process ${pid:-none}," \
    "running ${exe:-nothing}; $log:" >&2
  head -c 600 "$log" >&2
  return 1
}
holds_lock() {  # holds_lock <pid> <lock name>
  ls -l "/proc/$1/fd" 2>/dev/null | grep -q "/run/cuttlefish-virtuallte/locks/$2\$"
}

case "$phase" in

# ---------------------------------------------------------------------------
install)
step "systemd as PID 1"
check "PID 1 is systemd ($(cat /proc/1/comm))" test "$(cat /proc/1/comm)" = systemd
check "/run/systemd/system exists (the postinst's systemd path)" test -d /run/systemd/system
check "no policy-rc.d (as on a host)" test ! -e /usr/sbin/policy-rc.d
# A control unit without the sandbox must write the file, so that a
# systemd-run failing for another reason cannot pass for the sandbox.
systemd-run --wait --quiet touch /usr/cfvl-sandbox-control 2>/dev/null
check "a transient unit without ProtectSystem writes to /usr (control, exit $?)" \
  test -e /usr/cfvl-sandbox-control
rm -f /usr/cfvl-sandbox-control
systemd-run --wait --quiet -p ProtectSystem=strict touch /usr/cfvl-sandbox-probe 2>/dev/null
status=$?
check "the unit sandbox applies here (ProtectSystem=strict refuses a write to /usr, exit $status)" \
  test "$status" -ne 0 -a ! -e /usr/cfvl-sandbox-probe
rm -f /usr/cfvl-sandbox-probe
systemctl reset-failed  # the probe's failed unit is ours, not the host's

step "fresh install"
apt-get update -qq
install -d -m 0755 /etc/apt/keyrings
curl -fsSL https://us-apt.pkg.dev/doc/repo-signing-key.gpg \
  | gpg --dearmor -o /etc/apt/keyrings/cuttlefish.gpg
echo "deb [signed-by=/etc/apt/keyrings/cuttlefish.gpg]" \
  "https://us-apt.pkg.dev/projects/android-cuttlefish-artifacts" \
  "android-cuttlefish main" > /etc/apt/sources.list.d/cuttlefish.list
apt-get update -qq
cf=$(apt-cache madison cuttlefish-base | awk '$3 ~ /^1\.57\.15/ {print $3; exit}')
[[ -n "$cf" ]] || { fail "cuttlefish-base 1.57.15 is in the repository"; finish; }
apt-get install -y "cuttlefish-base=$cf" "cuttlefish-user=$cf" "$vlte" \
  > /out/apt-install-official.log 2>&1
status=$?
check "apt installs cuttlefish-base $cf, cuttlefish-user $cf and $(basename "$vlte")" test "$status" -eq 0
verify_all official
getent group kvm >/dev/null || groupadd --system kvm
useradd -m -s /bin/bash -G cvdnetwork,kvm alice
snapshot > "$state/snapshot-before.txt"
cp "$state/snapshot-before.txt" /out/snapshot-before.txt
before=$(unit_prop ExecMainStartTimestampMonotonic)
apt_ours /out/apt-install.log "$ours"
status=$?
check "apt installs $(basename "$ours")" test "$status" -eq 0
check "... without a WARNING or NOTE" \
  bash -c "! grep -q 'cuttlefish-virtuallte: \(WARNING\|NOTE\)' /out/apt-install.log"
dpkg-query -W cuttlefish-base cuttlefish-user virtuallte cuttlefish-virtuallte \
  | tee /out/versions.txt
check "the sync unit is enabled ($(systemctl is-enabled $UNIT))" \
  test "$(systemctl is-enabled $UNIT)" = enabled
check "the postinst started the unit" unit_ran_since "$before"
check "... which exited 0 (ExecMainStatus=$(unit_prop ExecMainStatus), Result=$(unit_prop Result))" \
  test "$(unit_prop ExecMainStatus)" = 0 -a "$(unit_prop Result)" = success
check "... and has a start time limit, so dpkg never waits on it for ever (TimeoutStartUSec=$(unit_prop TimeoutStartUSec))" \
  test "$(unit_prop TimeoutStartUSec)" = "1min 30s"
journalctl -u "$UNIT" --no-pager -o cat | tail -3
check_run_dirs
check_data_runs "after the installation"
check "... with no restart" test "$(systemctl show -p NRestarts --value $DATA)" = 0
journalctl -u "$DATA" --no-pager -o cat | tail -3
check "the group cuttlefish-virtuallte is a system group" \
  test "$(getent group cuttlefish-virtuallte | cut -d: -f3)" -lt 1000
check "the gc timer is not enabled" \
  test ! -e /etc/systemd/user/timers.target.wants/cuttlefish-virtuallte-gc.timer
verify_all installed cuttlefish-virtuallte
ldd_all installed
for u in /usr/lib/systemd/system/$UNIT; do
  systemd-analyze verify "$u" > /out/analyze.txt 2>&1
  check "systemd-analyze verify $u" test $? -eq 0
done
systemctl is-system-running > /out/system-state-install.txt
systemctl --failed --no-legend >> /out/system-state-install.txt
echo "system state: $(cat /out/system-state-install.txt)"

step "a sync that overruns its time limit"
# A drop-in makes the unit's program hang past a 2 s limit: the postinst
# must report it and go on, never wait for ever.
mkdir -p /etc/systemd/system/$UNIT.d
printf '[Service]\nTimeoutStartSec=2\nExecStart=\nExecStart=/bin/sleep 30\n' \
  > /etc/systemd/system/$UNIT.d/cfvl-timeout.conf
systemctl daemon-reload
started=$(date +%s)
DPKG_MAINTSCRIPT_PACKAGE=cuttlefish-virtuallte DPKG_MAINTSCRIPT_NAME=postinst \
  /var/lib/dpkg/info/cuttlefish-virtuallte.postinst configure \
  "$(dpkg-query -W -f '${Version}' cuttlefish-virtuallte)" > /out/postinst-timeout.log 2>&1
status=$?
cat /out/postinst-timeout.log
check "the postinst goes on when the sync unit times out (exit $status, $(( $(date +%s) - started )) s)" \
  test "$status" = 0 -a $(( $(date +%s) - started )) -lt 25
check "... with a WARNING naming the time limit" \
  grep -q "WARNING: .*did not finish within its time limit" /out/postinst-timeout.log
check "... the unit's Result is timeout ($(unit_prop Result))" \
  test "$(unit_prop Result)" = timeout
rm -rf /etc/systemd/system/$UNIT.d
systemctl daemon-reload
systemctl reset-failed "$UNIT"
systemctl start "$UNIT"
check "... and without the drop-in, the unit succeeds again ($(unit_prop Result))" \
  test "$(unit_prop Result)" = success

step "boot ordering"
systemctl list-dependencies --after --plain --no-pager "$UNIT" > /out/deps-after.txt
systemctl list-dependencies --before --plain --no-pager "$UNIT" > /out/deps-before.txt
systemctl list-dependencies --reverse --plain --no-pager "$UNIT" > /out/deps-reverse.txt
check "the sync runs after systemd-tmpfiles-setup.service" \
  grep -q 'systemd-tmpfiles-setup.service' /out/deps-after.txt
check "... and after local-fs.target" grep -q 'local-fs.target' /out/deps-after.txt
check "... before cuttlefish-host-resources.service" \
  grep -q 'cuttlefish-host-resources.service' /out/deps-before.txt
check "... before cuttlefish-operator.service" \
  grep -q 'cuttlefish-operator.service' /out/deps-before.txt
check "... wanted by multi-user.target" grep -q 'multi-user.target' /out/deps-reverse.txt
check "... Wants systemd-tmpfiles-setup.service" \
  bash -c "systemctl show -p Wants --value $UNIT | grep -q systemd-tmpfiles-setup.service"

step "udev rule (no udev daemon in a container)"
rule=/usr/lib/udev/rules.d/72-cuttlefish-virtuallte.rules
if udevadm verify --help >/dev/null 2>&1; then
  udevadm verify "$rule" > /out/udevadm-verify.txt 2>&1
  check "udevadm verify $rule" test $? -eq 0
  cat /out/udevadm-verify.txt
else
  echo "udevadm verify: not in this systemd ($(systemctl --version | head -1))"
fi
# No VirtualLTE device can be made here: a device that is not one must be
# left alone (no link, no group), and the rules must parse.
udevadm test --action=add /sys/class/mem/null > /out/udevadm-test-null.txt 2>&1
check "udevadm test on /sys/class/mem/null reads the rule" \
  grep -q '72-cuttlefish-virtuallte.rules' /out/udevadm-test-null.txt
check "... and the rule does not touch that device" \
  bash -c "! grep -qi 'cuttlefish-virtuallte/\|CUTTLEFISH_VIRTUALLTE_SERIAL=' /out/udevadm-test-null.txt"

step "activation and a user's group"
adduser --quiet alice cuttlefish-virtuallte
modem_device
cvd-virtuallte activate 3 --user=alice \
  --mbim-device=/dev/cuttlefish-virtuallte/deadbeef0001 \
  --audio-device=hw:CARD=VirtualLTE,DEV=0 --allow-unqualified-host \
  > /out/activate.log 2>&1
check "activate 3 as root" test $? -eq 0
cp /etc/cuttlefish-virtuallte/instance-3.conf "$state/instance-3.conf"
tools=/home/alice/fetched/host
images=/home/alice/fetched/images
as_alice bash -c "
  set -e
  mkdir -p $tools/bin $tools/etc $images
  for b in run_cvd modem_simulator webRTC assemble_cvd launch_cvd \
           process_sandboxer stop_cvd cvd_internal_start cvd_internal_stop \
           cvd_internal_status; do
    printf '#!/bin/sh\necho android %s\n' \$b > $tools/bin/\$b
    chmod 0755 $tools/bin/\$b
  done
  echo 'symlinks { link_name: \"bin/modem_simulator\" }' \
    > $tools/etc/debian_substitution_marker
"
as_alice cvd-virtuallte create 3 --host-tools=$tools --product-path=$images \
  --nostart > /out/create.log 2>&1
check "the user creates group virtuallte_3 (--nostart)" test $? -eq 0
farm=$(readlink -f /var/tmp/cvd/"$(id -u alice)"/*/artifacts/host_tools)
echo "$farm" > "$state/farm"
check "its host tools are a farm" test -f "$farm/.cfvl/farm.json"
# The instance configuration run_cvd's assemble_cvd would write, with the
# keys the dispatchers read (docs/compatibility.md).
cat > /home/alice/cuttlefish_config.json <<'EOF'
{"root_dir": "/home/alice/rt",
 "instances": {"3": {"modem_simulator_host_id": 1003,
   "ril_ipaddr": "192.168.97.2", "ril_prefixlen": 30,
   "ril_gateway": "192.168.97.1", "ril_dns": "8.8.8.8",
   "enable_audio": true, "enable_modem_simulator": true,
   "modem_simulator_instance_number": 1}}}
EOF
chown alice: /home/alice/cuttlefish_config.json

step "reinstall"
before=$(unit_prop ExecMainStartTimestampMonotonic)
apt_ours /out/apt-reinstall.log --reinstall "$ours"
check "reinstallation succeeds" test $? -eq 0
check "... without a WARNING" no_warning /out/apt-reinstall.log
check "... the unit ran again and exited 0" \
  bash -c "[[ \$(systemctl show -p ExecMainStartTimestampMonotonic --value $UNIT) != $before && \$(systemctl show -p ExecMainStatus --value $UNIT) == 0 ]]"
check "... the lock files of instance 3 are there" \
  test -f /run/cuttlefish-virtuallte/locks/instance-3.modem
verify_all reinstalled cuttlefish-virtuallte
ldd_all reinstalled

step "postinst: invalid activation (sync status 1, through the unit)"
install -m 0644 /dev/null /etc/cuttlefish-virtuallte/instance-5.conf
echo 'not an activation' > /etc/cuttlefish-virtuallte/instance-5.conf
apt_ours /out/apt-reinstall-invalid.log --reinstall "$ours"
check "reinstallation with an invalid activation succeeds" test $? -eq 0
check "... with the WARNING for status 1" \
  grep -q 'WARNING: cuttlefish-virtuallte-sync exited with status 1' /out/apt-reinstall-invalid.log
check "... naming the journal" \
  grep -q "journalctl -u $UNIT" /out/apt-reinstall-invalid.log
check "... the unit's ExecMainStatus is 1 ($(unit_prop ExecMainStatus))" \
  test "$(unit_prop ExecMainStatus)" = 1
check "... the package is configured" test "$(pkg_status cuttlefish-virtuallte)" = installed
grep 'Could not execute systemctl' /out/apt-reinstall-invalid.log \
  && echo "(deb-systemd-invoke's own message when the start fails)"
journalctl -u "$UNIT" --no-pager -o cat -n 3
rm /etc/cuttlefish-virtuallte/instance-5.conf

step "postinst: unit disabled by the administrator"
systemctl disable "$UNIT" 2>&1
systemctl disable --now "$DATA" 2>&1
before=$(unit_prop ExecMainStartTimestampMonotonic)
apt_ours /out/apt-reinstall-disabled.log --reinstall "$ours"
check "reinstallation succeeds" test $? -eq 0
check "... with the NOTE that the sync did not run" \
  grep -q "NOTE: $UNIT did not run" /out/apt-reinstall-disabled.log
check "... the unit did not run" test "$(unit_prop ExecMainStartTimestampMonotonic)" = "$before"
check "... and stays disabled ($(systemctl is-enabled $UNIT))" \
  test "$(systemctl is-enabled $UNIT)" = disabled
check "... the mobile data service stays disabled and stopped ($(data_state))" \
  test "$(data_state)" = "disabled inactive 0"
systemctl enable "$UNIT" 2>&1
systemctl enable --now "$DATA" 2>&1
check_data_runs "enabled again"

step "postinst: unit masked by the administrator"
systemctl mask "$UNIT" 2>&1
before=$(unit_prop ExecMainStartTimestampMonotonic)
apt_ours /out/apt-reinstall-masked.log --reinstall "$ours"
check "reinstallation succeeds" test $? -eq 0
check "... with the NOTE that the sync did not run" \
  grep -q "NOTE: $UNIT did not run" /out/apt-reinstall-masked.log
check "... the unit did not run" test "$(unit_prop ExecMainStartTimestampMonotonic)" = "$before"
check "... and stays masked ($(systemctl is-enabled $UNIT))" \
  test "$(systemctl is-enabled $UNIT)" = masked
systemctl unmask "$UNIT" 2>&1

step "postinst: start denied by policy-rc.d"
printf '#!/bin/sh\nexit 101\n' > /usr/sbin/policy-rc.d
chmod 0755 /usr/sbin/policy-rc.d
before=$(unit_prop ExecMainStartTimestampMonotonic)
apt_ours /out/apt-reinstall-policy.log --reinstall "$ours"
check "reinstallation succeeds" test $? -eq 0
check "... with the NOTE that the sync did not run" \
  grep -q "NOTE: $UNIT did not run" /out/apt-reinstall-policy.log
check "... the unit did not run" test "$(unit_prop ExecMainStartTimestampMonotonic)" = "$before"
rm /usr/sbin/policy-rc.d
check "the unit is enabled again ($(systemctl is-enabled $UNIT))" \
  test "$(systemctl is-enabled $UNIT)" = enabled
verify_all after-postinst-paths cuttlefish-virtuallte
# The boot phase checks that the sync makes the lock files again.
finish
;;

# ---------------------------------------------------------------------------
boot)
step "reboot (container restart)"
check "PID 1 is systemd" test "$(cat /proc/1/comm)" = systemd
systemctl is-system-running > /out/system-state-boot.txt
systemctl --failed --no-legend >> /out/system-state-boot.txt
echo "system state: $(cat /out/system-state-boot.txt)"
tmpfiles_done=$(systemctl show -p ExecMainExitTimestampMonotonic --value systemd-tmpfiles-setup.service)
sync_start=$(unit_prop ExecMainStartTimestampMonotonic)
echo "systemd-tmpfiles-setup.service exited at $tmpfiles_done us; $UNIT started at $sync_start us (monotonic)"
check "the sync ran at boot" test "${sync_start:-0}" -gt 0
check "... after systemd-tmpfiles-setup.service had finished" \
  test "${sync_start:-0}" -gt "${tmpfiles_done:-0}" -a "${tmpfiles_done:-0}" -gt 0
check "... and exited 0 (ExecMainStatus=$(unit_prop ExecMainStatus), Result=$(unit_prop Result))" \
  test "$(unit_prop ExecMainStatus)" = 0 -a "$(unit_prop Result)" = success
check_run_dirs
for f in instance-3.modem instance-3.webrtc; do
  check "the sync made locks/$f again, for the activation" \
    test "$(cat "/run/cuttlefish-virtuallte/locks/$f" 2>/dev/null)" = \
         "$(sha256sum /etc/cuttlefish-virtuallte/instance-3.conf | cut -d' ' -f1)"
done
check "... root:cuttlefish-virtuallte 0640" \
  test "$(mode /run/cuttlefish-virtuallte/locks/instance-3.modem)" = "640 root:cuttlefish-virtuallte"
journalctl -u "$UNIT" --no-pager -o short-monotonic | tail -4
verify_all boot cuttlefish-virtuallte
finish
;;

# ---------------------------------------------------------------------------
lifecycle)
farm=$(cat "$state/farm")

step "upgrade"
from=$(pkg_version cuttlefish-virtuallte)
before=$(unit_prop ExecMainStartTimestampMonotonic)
inode_before=$(stat -c %i $prefix/bin/modem_simulator)
check_data_runs "after the boot"
data_before=$(systemctl show -p MainPID --value "$DATA")
apt_ours /out/apt-upgrade.log "$upgrade"
status=$?
check "apt upgrades $from to $(pkg_version cuttlefish-virtuallte)" \
  bash -c "test $status -eq 0 && dpkg --compare-versions '$(pkg_version cuttlefish-virtuallte)' gt '$from'"
check "... without a WARNING" no_warning /out/apt-upgrade.log
check "... the unit ran and exited 0" \
  bash -c "[[ \$(systemctl show -p ExecMainStartTimestampMonotonic --value $UNIT) != $before && \$(systemctl show -p ExecMainStatus --value $UNIT) == 0 ]]"
check "... the unit is still enabled" test "$(systemctl is-enabled $UNIT)" = enabled
check_data_runs "after the upgrade"
check "... restarted on the new program" \
  test "$(systemctl show -p MainPID --value "$DATA")" != "$data_before"
check "... the activation file is kept" \
  cmp -s "$state/instance-3.conf" /etc/cuttlefish-virtuallte/instance-3.conf
check "... the modem is a new file (inode $inode_before -> $(stat -c %i $prefix/bin/modem_simulator))" \
  test "$(stat -c %i $prefix/bin/modem_simulator)" != "$inode_before"
as_alice cuttlefish-virtuallte-farm verify "$farm" > /out/verify-after-upgrade.log 2>&1
check "the group's farm is stale after the upgrade (made by the old version)" \
  test $? -ne 0
cat /out/verify-after-upgrade.log
verify_all upgraded cuttlefish-virtuallte
ldd_all upgraded

step "rollback (downgrade)"
apt_ours /out/apt-downgrade.log --allow-downgrades "$ours"
status=$?
check "apt downgrades to $(pkg_version cuttlefish-virtuallte)" \
  bash -c "test $status -eq 0 && test '$(pkg_version cuttlefish-virtuallte)' = '$from'"
check "... without a WARNING" no_warning /out/apt-downgrade.log
check "... the farm made by this version verifies again" \
  as_alice cuttlefish-virtuallte-farm verify "$farm"
verify_all downgraded cuttlefish-virtuallte
ldd_all downgraded

step "upgrade with a VirtualLTE instance running"
pid=$(start_instance /out/instance.log)
check "the instance's modem runs (pid ${pid:-none})" test -n "$pid"
pid=${pid:-0}
head -3 /out/instance.log | cut -c1-300
check "... started through the dispatcher (the unqualified-host WARNING)" \
  grep -q 'modem_simulator dispatcher: WARNING: the official host tools' /out/instance.log
check "... it is our modem ($(readlink /proc/$pid/exe))" \
  test "$(readlink /proc/$pid/exe)" = $prefix/bin/modem_simulator
inode_before=$(stat -c %i $prefix/bin/modem_simulator)
check "... running from inode $inode_before" \
  test "$(stat -L -c %i /proc/$pid/exe)" = "$inode_before"
check "... holding locks/instance-3.modem" holds_lock "$pid" instance-3.modem
check "... and its MBIM device's lock" holds_lock "$pid" 'mbim-.*'
check "cvd-virtuallte status (as alice): the modem's instance lock is held" \
  bash -c "$(declare -f as_alice); as_alice cvd-virtuallte status 3 > /out/status-running.log 2>&1; grep -q 'instance locks: modem held' /out/status-running.log"
# The administrator changes the activation of the running instance: the
# sync must refuse to apply it (status 2).
sed -i 's/^sandbox=on$/sandbox=off/' /etc/cuttlefish-virtuallte/instance-3.conf
before=$(unit_prop ExecMainStartTimestampMonotonic)
apt_ours /out/apt-upgrade-running.log "$upgrade"
check "apt upgrades while the instance runs" test $? -eq 0
check "... the package is configured" test "$(pkg_status cuttlefish-virtuallte)" = installed
check "... with the WARNING for sync status 2" \
  grep -q 'WARNING: cuttlefish-virtuallte-sync exited with status 2' /out/apt-upgrade-running.log
check "... the unit's ExecMainStatus is 2 ($(unit_prop ExecMainStatus))" \
  test "$(unit_prop ExecMainStatus)" = 2
journalctl -u "$UNIT" --no-pager -o cat -n 4 | cut -c1-300
check "the instance's modem still runs" kill -0 "$pid"
check "... from its old inode $inode_before ($(readlink /proc/$pid/exe))" \
  test "$(stat -L -c %i /proc/$pid/exe)" = "$inode_before"
check "... the installed modem is a new file ($(stat -c %i $prefix/bin/modem_simulator))" \
  test "$(stat -c %i $prefix/bin/modem_simulator)" != "$inode_before"
check "... it still holds locks/instance-3.modem" holds_lock "$pid" instance-3.modem
cp "$state/instance-3.conf" /etc/cuttlefish-virtuallte/instance-3.conf
cvd-virtuallte sync > /out/sync-restored.log 2>&1
check "with the activation restored, the sync succeeds while it runs" test $? -eq 0
verify_all upgraded-running cuttlefish-virtuallte
ldd_all upgraded-running

step "a running group is never refreshed; once stopped, it is"
group_dir=$(dirname "$(dirname "$(ls -d /var/tmp/cvd/"$(id -u alice)"/*/artifacts/host_tools)")")
as_alice sh -c "echo user data > '$group_dir/cfvl-userdata-marker'"
farm_json=$(sha256sum "$farm/.cfvl/farm.json")
# run_cvd restarting the modem of the running group: the new dispatcher
# refuses the farm of the old version.
raw_restart() {  # raw_restart <log>: the farm's modem as run_cvd starts it
  runuser -u alice -- env -i PATH=/usr/bin:/bin HOME=/home/alice USER=alice \
    LOGNAME=alice CUTTLEFISH_INSTANCE=3 \
    CUTTLEFISH_CONFIG_FILE=/home/alice/cuttlefish_config.json \
    timeout 20 "$farm/bin/modem_simulator" > "$1" 2>&1 < /dev/null
}
raw_restart /out/restart-in-running-group.log
status=$?
head -c 600 /out/restart-in-running-group.log; echo
check "a restart inside the running group is refused (exit $status)" \
  test "$status" -ne 0 -a "$status" -ne 124
check "... explicitly: the farm was made by the other version" \
  grep -q 'farm built for another cuttlefish-virtuallte' /out/restart-in-running-group.log
check "... naming cvd-virtuallte refresh" \
  grep -q 'cvd-virtuallte refresh' /out/restart-in-running-group.log
as_alice cvd-virtuallte refresh 3 > /out/refresh-running.log 2>&1
status=$?
cat /out/refresh-running.log | cut -c1-300
check "cvd-virtuallte refresh 3 is refused while the instance runs (exit $status)" \
  bash -c "test $status = 1 && grep -q 'instance 3 still runs' /out/refresh-running.log"
for command in start restart powerwash; do
  as_alice cvd-virtuallte $command 3 > /out/$command-running-stale.log 2>&1
  status=$?
  check "cvd-virtuallte $command 3 is refused too (exit $status), nothing stopped" \
    bash -c "test $status = 1 && kill -0 $pid && ! grep -q 'refreshed the farm' /out/$command-running-stale.log"
done
check "... the farm is unchanged" \
  test "$(sha256sum "$farm/.cfvl/farm.json")" = "$farm_json"
check "... the instance's modem still runs" kill -0 "$pid"
kill "$pid"
for _ in $(seq 1 20); do kill -0 "$pid" 2>/dev/null || break; sleep 0.5; done
check "the instance stopped" bash -c "! kill -0 $pid 2>/dev/null"
raw_restart /out/raw-start-stale.log
status=$?
check "a raw start of the stopped group on the stale farm fails (exit $status)" \
  test "$status" -ne 0 -a "$status" -ne 124
check "... naming cvd-virtuallte refresh" \
  grep -q 'cvd-virtuallte refresh' /out/raw-start-stale.log
# alice's own non-dumpable processes, as sshd's session process or
# ssh-agent are (prctl(PR_SET_DUMPABLE, 0)): their environment is
# unreadable to her. perl, run through a link named as the program, makes
# the call and sleeps.
mkdir -p /opt/cfvl-nd
ln -s /usr/bin/perl /opt/cfvl-nd/cfvl-agent
ln -s /usr/bin/perl /opt/cfvl-nd/modem_simulator
nr_prctl=$(case $(uname -m) in aarch64) echo 167 ;; x86_64) echo 157 ;; esac)
non_dumpable() {  # non_dumpable <program>: runs it as alice, prints its pid
  setpriv --reuid=alice --regid=alice --init-groups "/opt/cfvl-nd/$1" \
    -e "syscall($nr_prctl, 4, 0, 0, 0, 0) == 0 or die \"prctl: \$!\"; sleep 600" \
    </dev/null >/dev/null 2>&1 &
  echo $!
}
nd_modem=$(non_dumpable modem_simulator)
nd_agent=$(non_dumpable cfvl-agent)
sleep 0.5
check "alice's non-dumpable processes run, their environment unreadable to her (pids $nd_modem $nd_agent)" \
  bash -c "kill -0 $nd_modem && kill -0 $nd_agent && ! runuser -u alice -- cat /proc/$nd_modem/environ >/dev/null 2>&1 && ! runuser -u alice -- cat /proc/$nd_agent/environ >/dev/null 2>&1"
as_alice cvd-virtuallte refresh 3 > /out/refresh-nd-modem.log 2>&1
status=$?
cat /out/refresh-nd-modem.log | cut -c1-300
check "refresh is refused while one named modem_simulator cannot be read (exit $status)" \
  bash -c "test $status = 1 && grep -q 'could not be read' /out/refresh-nd-modem.log"
kill "$nd_modem"; sleep 0.2
as_alice cvd-virtuallte refresh 3 > /out/refresh-stopped.log 2>&1
status=$?
cat /out/refresh-stopped.log
check "cvd-virtuallte refresh 3 refreshes the stopped group's farm (exit $status)" \
  bash -c "test $status = 0 && grep -q 'refreshed the farm $farm of group virtuallte_3' /out/refresh-stopped.log"
check "... with only a note for alice's unrelated non-dumpable process" \
  grep -q "note: 1 of this user's processes could not be read (pid $nd_agent (cfvl-agent))" /out/refresh-stopped.log
kill "$nd_agent"; sleep 0.2
rm -rf /opt/cfvl-nd
check "... at the same path, which the group still links" \
  test "$(readlink -f "$group_dir/artifacts/host_tools")" = "$farm"
check "... and which verifies" as_alice cuttlefish-virtuallte-farm verify "$farm"
check "... the group's data is kept" \
  grep -qx 'user data' "$group_dir/cfvl-userdata-marker"
check "... nothing left over in the farms directory" \
  bash -c "! ls -a '$(dirname "$farm")' | grep -q '^\.tmp-\|^\.trash-'"
pid=$(start_instance /out/instance-refreshed.log)
check "the instance starts again from the refreshed farm (pid ${pid:-none})" \
  test -n "$pid"
pid=${pid:-0}
check "... running the upgraded modem (inode $(stat -c %i $prefix/bin/modem_simulator))" \
  test "$(stat -L -c %i /proc/$pid/exe)" = "$(stat -c %i $prefix/bin/modem_simulator)"
check "... holding locks/instance-3.modem" holds_lock "$pid" instance-3.modem

step "remove with the instance running"
apt-get remove -y cuttlefish-virtuallte > /out/apt-remove-running.log 2>&1
check "removal succeeds" test $? -eq 0
check "... the prerm's NOTE that VirtualLTE instances run" \
  grep -q 'NOTE: VirtualLTE instances are running' /out/apt-remove-running.log
check "... the package is in state config-files" \
  test "$(pkg_status cuttlefish-virtuallte)" = config-files
check "... our programs are gone" test ! -e $prefix -a ! -e /usr/bin/cvd-virtuallte
check "... the unit is masked ($(systemctl is-enabled $UNIT 2>&1))" \
  test "$(systemctl is-enabled $UNIT 2>&1)" = masked
check "... the mobile data service is stopped and masked ($(data_state))" \
  test "$(data_state)" = "masked inactive 0"
check "... the instance's modem still runs" kill -0 "$pid"
check "... the activation files and /run/cuttlefish-virtuallte stay" \
  test -f /etc/cuttlefish-virtuallte/instance-3.conf -a -d /run/cuttlefish-virtuallte/locks
verify_all removed-running

step "purge with the instance running (a lock held)"
dpkg --purge cuttlefish-virtuallte > /out/purge-running.log 2>&1
check "purge succeeds" test $? -eq 0
cat /out/purge-running.log
check "... with the WARNING that an instance runs" \
  grep -q 'WARNING: a VirtualLTE instance still runs' /out/purge-running.log
check "... /etc/cuttlefish-virtuallte and /run/cuttlefish-virtuallte stay" \
  test -f /etc/cuttlefish-virtuallte/instance-3.conf -a -d /run/cuttlefish-virtuallte/locks
check "... the package is purged ($(pkg_status cuttlefish-virtuallte || true))" \
  bash -c "! dpkg-query -W -f='\${db:Status-Status}' cuttlefish-virtuallte 2>/dev/null | grep -qv not-installed"
check "... the instance's modem still runs" kill -0 "$pid"
verify_all purged-running
kill "$pid"
sleep 1
check "the instance stopped" bash -c "! kill -0 $pid 2>/dev/null"

step "reinstall after purge (leftovers)"
before=$(unit_prop ExecMainStartTimestampMonotonic)
apt_ours /out/apt-install-leftovers.log "$upgrade"
check "installation over the leftovers succeeds" test $? -eq 0
check "... without a WARNING" no_warning /out/apt-install-leftovers.log
check "... the unit is enabled and ran, status 0" \
  bash -c "[[ \$(systemctl is-enabled $UNIT) == enabled && \$(systemctl show -p ExecMainStartTimestampMonotonic --value $UNIT) != $before && \$(systemctl show -p ExecMainStatus --value $UNIT) == 0 ]]"
verify_all reinstalled-leftovers cuttlefish-virtuallte
ldd_all reinstalled-leftovers

step "remove, then purge (nothing running)"
apt-get remove -y cuttlefish-virtuallte > /out/apt-remove.log 2>&1
check "removal succeeds" test $? -eq 0
check "... without the NOTE" bash -c "! grep -q 'NOTE: VirtualLTE instances are running' /out/apt-remove.log"
verify_all removed
apt-get purge -y cuttlefish-virtuallte > /out/apt-purge.log 2>&1
check "purge succeeds" test $? -eq 0
check "... without a WARNING" no_warning /out/apt-purge.log
check "... /etc/cuttlefish-virtuallte is deleted" test ! -e /etc/cuttlefish-virtuallte
check "... /run/cuttlefish-virtuallte is deleted" test ! -e /run/cuttlefish-virtuallte
check "... the unit is neither enabled nor masked" \
  test ! -e /etc/systemd/system/multi-user.target.wants/$UNIT -a ! -e /etc/systemd/system/$UNIT
check "... nor the mobile data service, which is stopped" \
  test ! -L /etc/systemd/system/multi-user.target.wants/$DATA -a ! -L /etc/systemd/system/$DATA \
    -a "$(systemctl is-active $DATA)" = inactive
check "... the group cuttlefish-virtuallte stays" getent group cuttlefish-virtuallte
check "... the official packages and virtuallte are installed" \
  test "$(pkg_status cuttlefish-base)$(pkg_status cuttlefish-user)$(pkg_status virtuallte)" = installedinstalledinstalled
verify_all purged
# What our package alone pulled in (ALSA, libmbim, ...), as piuparts does.
apt-get autoremove --purge -y > /out/apt-autoremove.log 2>&1
check "apt autoremove --purge" test $? -eq 0
grep '^Purging\|^Removing' /out/apt-autoremove.log
verify_all autoremoved
snapshot > /out/snapshot-after-purge.txt
diff "$state/snapshot-before.txt" /out/snapshot-after-purge.txt > /out/snapshot.diff
echo "files before the first installation vs after the purge:"
cat /out/snapshot.diff
check "no file of the package is left (outside homes, /var/tmp, logs, caches)" \
  bash -c "! grep -i 'cuttlefish-virtuallte' /out/snapshot.diff"
# snapshot() records each path's name, type, mode and owner, not its
# contents, and prunes the trees listed there.
check "... and no other path, type, mode or owner changed (metadata only, pruned trees excluded)" \
  test ! -s /out/snapshot.diff

step "reinstall after purge"
apt_ours /out/apt-install-after-purge.log "$ours"
check "installation after the purge succeeds" test $? -eq 0
check "... without a WARNING" no_warning /out/apt-install-after-purge.log
check "... the unit is enabled and exited 0" \
  test "$(systemctl is-enabled $UNIT)" = enabled -a "$(unit_prop ExecMainStatus)" = 0
check_data_runs "after the purge and a new installation"
check_run_dirs
check "... /etc/cuttlefish-virtuallte has only the README" \
  test "$(ls /etc/cuttlefish-virtuallte)" = README
verify_all reinstalled-after-purge cuttlefish-virtuallte
ldd_all reinstalled-after-purge
finish
;;

*)
  echo "unknown phase $phase" >&2
  exit 1
  ;;
esac
