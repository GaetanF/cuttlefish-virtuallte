#!/bin/bash
# Runs inside a plain debian:<release> container as root (see
# scripts/coexistence-test.sh). Packages in /debs (read-only), evidence in
# /out. Every check prints "PASS <what>" or "FAIL <what>"; the exit status is
# the number of failures.
set -uo pipefail

failures=0
pass() { echo "PASS $*"; }
fail() { echo "FAIL $*"; failures=$((failures + 1)); }
check() {  # check <what> <command...>
  local what=$1
  shift
  if "$@"; then pass "$what"; else fail "$what"; fi
}
as() {  # as <user> <command...>
  local user=$1
  shift
  runuser -u "$user" -- env -i PATH=/usr/bin:/bin HOME="/home/$user" \
    USER="$user" LOGNAME="$user" "$@"
}
give_back() {
  [[ -n "${CFVL_OUT_OWNER:-}" ]] && chown -R "$CFVL_OUT_OWNER" /out
}
trap give_back EXIT
exec > >(tee /out/coexistence.log) 2>&1

export DEBIAN_FRONTEND=noninteractive
common=/usr/lib/cuttlefish-common
prefix=/usr/lib/cuttlefish-virtuallte
mkdir -p /var/cache/cfvl-debs
cp /debs/*.deb /var/cache/cfvl-debs/
chmod 0644 /var/cache/cfvl-debs/*.deb
ours=$(ls /var/cache/cfvl-debs/cuttlefish-virtuallte_*.deb)
vlte=$(ls /var/cache/cfvl-debs/virtuallte_*.deb)

# --- The packages: the official ones from their repository, VirtualLTE's,
# ours.
apt-get update -qq
apt-get install -y -qq ca-certificates curl gnupg libcap2-bin procps \
  python3-minimal >/dev/null
install -d -m 0755 /etc/apt/keyrings
curl -fsSL https://us-apt.pkg.dev/doc/repo-signing-key.gpg \
  | gpg --dearmor -o /etc/apt/keyrings/cuttlefish.gpg
echo "deb [signed-by=/etc/apt/keyrings/cuttlefish.gpg]" \
  "https://us-apt.pkg.dev/projects/android-cuttlefish-artifacts" \
  "android-cuttlefish main" > /etc/apt/sources.list.d/cuttlefish.list
apt-get update -qq
cf=$(apt-cache madison cuttlefish-base | awk '$3 ~ /^1\.57\.15/ {print $3; exit}')
[[ -n "$cf" ]] || { fail "cuttlefish-base 1.57.15 is in the repository"; exit "$failures"; }
apt-get install -y "cuttlefish-base=$cf" "cuttlefish-user=$cf" "$vlte" "$ours" \
  > /out/apt-install.log 2>&1
check "apt installs cuttlefish-base $cf, cuttlefish-user $cf, virtuallte and ours" test $? -eq 0
dpkg-query -W cuttlefish-base cuttlefish-user virtuallte cuttlefish-virtuallte \
  | tee /out/versions.txt
verify_all() {  # verify_all <what>
  dpkg -V cuttlefish-base cuttlefish-user virtuallte cuttlefish-virtuallte \
    > "/out/dpkg-V-$1.txt" 2>&1
  local status=$?
  check "dpkg -V cuttlefish-base cuttlefish-user virtuallte cuttlefish-virtuallte ($1): clean" \
    test "$status" -eq 0 -a ! -s "/out/dpkg-V-$1.txt"
  cat "/out/dpkg-V-$1.txt"
}
verify_all installed
# Names, types, modes, owners, sizes, inodes, mtimes, link targets and file
# capabilities of the official tree (dpkg -V compares checksums only).
listing() {
  find "$common" -printf '%P %y %m %u:%g %s %i %T@ %l\n' | sort
  getcap -r "$common" 2>/dev/null | sort
}
listing > /out/common-before.txt

# --- Two users: alice runs VirtualLTE on instance 3, bob a native instance 1.
getent group kvm >/dev/null || groupadd --system kvm
useradd -m -s /bin/bash -G cvdnetwork,kvm,cuttlefish-virtuallte alice
useradd -m -s /bin/bash -G cvdnetwork,kvm bob
mkdir -p /dev/cuttlefish-virtuallte
ln -s /dev/null /dev/cuttlefish-virtuallte/deadbeef0001
cvd-virtuallte activate 3 --user=alice \
  --mbim-device=/dev/cuttlefish-virtuallte/deadbeef0001 \
  --audio-device=hw:CARD=VirtualLTE,DEV=0 --allow-unqualified-host \
  > /out/activate.log 2>&1
check "the administrator activates instance 3 for alice" test $? -eq 0
check "instance 1 has no activation (native)" \
  test ! -e /etc/cuttlefish-virtuallte/instance-1.conf

# Each user's host package, laid out as cvd fetch leaves it (stand-ins for
# Android's files, the substitution marker), and an empty images directory.
host_package() {  # host_package <user>
  local user=$1 tools=/home/$1/fetched/host_tools
  as "$user" bash -c "
    set -e
    mkdir -p $tools/bin $tools/etc /home/$user/fetched/images
    for b in run_cvd modem_simulator webRTC assemble_cvd launch_cvd \
             process_sandboxer stop_cvd cvd_internal_start cvd_internal_stop \
             cvd_internal_status; do
      printf '#!/bin/sh\necho android %s\n' \$b > $tools/bin/\$b
      chmod 0755 $tools/bin/\$b
    done
    echo 'symlinks { link_name: \"bin/modem_simulator\" }' \
      > $tools/etc/debian_substitution_marker
    echo '{\"cvd_files\": {}}' > $tools/fetcher_config.json
  "
}
host_package alice
host_package bob
native_create() {  # the native group, with cvd alone
  as bob bash -c "cd ~ && cvd --group_name=native_1 create --nostart \
    --host_path=/home/bob/fetched/host_tools \
    --product_path=/home/bob/fetched/images --instance_nums=1"
}
native_start() {  # cvd start: substitutes, then stops at assemble_cvd
  as bob bash -c "cd ~ && cvd --group_name=native_1 start"
}
virtuallte_create() {
  as alice cvd-virtuallte create 3 --host-tools=/home/alice/fetched/host_tools \
    --product-path=/home/alice/fetched/images --nostart
}
reset_both() {
  as bob cvd reset -y > /dev/null 2>&1
  as alice cvd-virtuallte remove 3 > /dev/null 2>&1
  as alice cvd reset -y > /dev/null 2>&1
}

group_host_tools() {  # group_host_tools <user>: the group's host tools
  readlink -f /var/tmp/cvd/"$(id -u "$1")"/*/artifacts/host_tools 2>/dev/null | head -1
}
check_groups() {  # check_groups <when>
  local when=$1 native farm
  as bob cvd fleet > "/out/fleet-bob-$when.json" 2>/dev/null
  as alice cvd fleet > "/out/fleet-alice-$when.json" 2>/dev/null
  check "cvd fleet (bob, $when): group native_1" \
    grep -q '"group_name" : "native_1"' "/out/fleet-bob-$when.json"
  check "cvd fleet (alice, $when): group virtuallte_3" \
    grep -q '"group_name" : "virtuallte_3"' "/out/fleet-alice-$when.json"
  native=$(group_host_tools bob)
  farm=$(group_host_tools alice)
  check "the native group's host tools are bob's host package ($native)" \
    test "$native" = /home/bob/fetched/host_tools
  check "the VirtualLTE group's host tools are a farm ($farm)" \
    test -f "$farm/.cfvl/farm.json"
  check "... whose bin/modem_simulator and bin/webRTC are our dispatchers" \
    test "$(readlink "$farm/bin/modem_simulator")" = "$prefix/dispatch/modem_simulator" \
      -a "$(readlink "$farm/bin/webRTC")" = "$prefix/dispatch/webRTC"
  check "... and its bin/run_cvd the official one" \
    test "$(readlink "$farm/bin/run_cvd")" = "$common/bin/run_cvd"
}

# --- One after the other.
echo "=== in sequence"
native_create > /out/native-create.log 2>&1
check "bob: cvd create --nostart (native_1, instance 1)" test $? -eq 0
virtuallte_create > /out/virtuallte-create.log 2>&1
check "alice: cvd-virtuallte create 3 --nostart" test $? -eq 0
check_groups sequence

# --- Both at once.
echo "=== in parallel"
reset_both
native_create > /out/native-create-parallel.log 2>&1 &
native_pid=$!
virtuallte_create > /out/virtuallte-create-parallel.log 2>&1 &
virtuallte_pid=$!
wait "$native_pid"
check "bob's cvd create, run alongside alice's" test $? -eq 0
wait "$virtuallte_pid"
check "alice's cvd-virtuallte create, run alongside bob's" test $? -eq 0
check_groups parallel
farm=$(group_host_tools alice)
native=$(group_host_tools bob)

# cvd start for both, at once: each stops at the official assemble_cvd (no
# images). cvd substitutes bob's host package before that, as upstream does.
native_start > /out/native-start.log 2>&1 &
native_pid=$!
as alice cvd-virtuallte start 3 > /out/virtuallte-start.log 2>&1 &
virtuallte_pid=$!
wait "$native_pid"
wait "$virtuallte_pid"
check "bob's cvd start ran the official assemble_cvd" grep -q 'assemble_cvd' /out/native-start.log
check "alice's start passed the farm check and ran cvd start" \
  grep -q 'assemble_cvd' /out/virtuallte-start.log
check "the native group's bin/modem_simulator leads to the official binary ($(readlink -f "$native/bin/modem_simulator"))" \
  test "$(readlink -f "$native/bin/modem_simulator")" = "$common/bin/modem_simulator"
check "the native group's bin/webRTC leads to the official binary" \
  test "$(readlink -f "$native/bin/webRTC")" = "$common/bin/webRTC"
check "the native group's bin/run_cvd leads to the official binary" \
  test "$(readlink -f "$native/bin/run_cvd")" = "$common/bin/run_cvd"
check "no dispatcher in the native group's host tools" \
  bash -c "! find -L '$native' -samefile $prefix/dispatch/modem_simulator 2>/dev/null | grep -q . && ! find -L '$native' -samefile $prefix/dispatch/webRTC 2>/dev/null | grep -q ."

# --- The modems, as run_cvd starts them, both at once.
echo "=== the modems of both instances, at once"
launcher='
import os, socket, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.bind("\0cfvl-coexist-modem-" + os.environ["CUTTLEFISH_INSTANCE"])
s.listen()
os.set_inheritable(s.fileno(), True)
os.execv(sys.argv[1], [sys.argv[1], "-server_fds=%d" % s.fileno(), "-sim_type=1"])
'
config() {  # config <user> <instance>: an instance configuration with the
  # keys the dispatchers read (docs/compatibility.md)
  local user=$1 n=$2
  as "$user" mkdir -p "/home/$user/rt/instances/cvd-$n/logs"
  cat > "/home/$user/cuttlefish_config.json" <<EOF
{"root_dir": "/home/$user/rt",
 "instances": {"$n": {"modem_simulator_host_id": $((1000 + n)),
   "ril_ipaddr": "192.168.97.2", "ril_prefixlen": 30,
   "ril_gateway": "192.168.97.1", "ril_dns": "8.8.8.8",
   "enable_audio": true, "enable_modem_simulator": true,
   "modem_simulator_instance_number": 1}}}
EOF
  chown "$user:" "/home/$user/cuttlefish_config.json"
}
launch() {  # launch <user> <instance> <program> <log>
  local user=$1 n=$2 program=$3 log=$4
  runuser -u "$user" -- env -i PATH=/usr/bin:/bin HOME="/home/$user" \
    USER="$user" LOGNAME="$user" CUTTLEFISH_INSTANCE="$n" \
    CUTTLEFISH_CONFIG_FILE="/home/$user/cuttlefish_config.json" \
    setsid python3 -c "$launcher" "$program" > "$log" 2>&1 < /dev/null &
}
config alice 3
config bob 1
launch alice 3 "$farm/bin/modem_simulator" /out/modem-virtuallte.log
launch bob 1 "$native/bin/modem_simulator" /out/modem-native.log
sleep 4
vpid=$(pgrep -u alice -x modem_simulator | head -1)
npid=$(pgrep -u bob -x modem_simulator | head -1)
echo "alice's modem: pid ${vpid:-none}; bob's modem: pid ${npid:-none}"
head -c 600 /out/modem-native.log; echo
check "the VirtualLTE instance's modem runs (pid ${vpid:-none})" test -n "$vpid"
check "... started through the farm's dispatcher (the unqualified-host WARNING)" \
  grep -q 'modem_simulator dispatcher: WARNING: the official host tools' /out/modem-virtuallte.log
check "... it is our modem ($(readlink /proc/${vpid:-0}/exe 2>&1))" \
  test "$(readlink /proc/${vpid:-0}/exe 2>/dev/null)" = $prefix/bin/modem_simulator
check "... holding instance 3's lock and its MBIM device's" \
  bash -c "ls -l /proc/${vpid:-0}/fd | grep -q 'locks/instance-3.modem\$' && ls -l /proc/${vpid:-0}/fd | grep -q 'locks/mbim-'"
check "... with the MBIM device of the activation" \
  bash -c "tr '\0' '\n' < /proc/${vpid:-0}/environ | grep -qx 'MODEM_MBIM_DEVICE=/dev/null'"
if [[ -n "$npid" ]]; then
  check "the native instance's modem is the official one ($(readlink /proc/$npid/exe))" \
    test "$(readlink /proc/$npid/exe)" = "$common/bin/modem_simulator"
  check "... without any MODEM_ variable" \
    bash -c "! tr '\0' '\n' < /proc/$npid/environ | grep -q '^MODEM_'"
  check "... and both run at once" kill -0 "$vpid"
else
  # The official modem needs a complete instance configuration, which only
  # assemble_cvd writes: it stops on this one. Its program is what counts.
  echo "the official modem exited on the stand-in configuration (above)"
fi
out=$(as bob env CUTTLEFISH_INSTANCE=1 "$native/bin/modem_simulator" --help 2>&1 | head -3)
check "the native group's modem_simulator is the official program (its --help)" \
  grep -q 'Flags from cuttlefish/host/commands/modem_simulator/main.cpp' <<<"$out"
check "... and no dispatcher message" bash -c "! grep -q dispatcher <<<'$out'"
# The farm, for an instance that is not activated: the dispatcher hands over
# to the official program, as for a native instance.
out=$(as alice env CUTTLEFISH_INSTANCE=1 "$farm/bin/modem_simulator" --help 2>&1 | head -3)
check "alice's farm for a non-activated instance runs the official modem (its --help)" \
  grep -q 'Flags from cuttlefish/host/commands/modem_simulator/main.cpp' <<<"$out"
as alice cvd-virtuallte status 3 > /out/status.log 2>&1
cat /out/status.log
check "cvd-virtuallte status: the VirtualLTE modem holds its instance lock" \
  grep -q 'instance locks: modem held' /out/status.log
check "... not 'running native'" bash -c "! grep -qi 'running native' /out/status.log"
check "... bob's native modem is not counted for instance 3" \
  bash -c "! grep -q 'pid ${npid:-none})' /out/status.log || [[ -z '$npid' ]]"

for p in $vpid $npid; do kill "$p" 2>/dev/null; done
sleep 1

# --- Nothing official changed.
reset_both
listing > /out/common-after.txt
diff /out/common-before.txt /out/common-after.txt > /out/common.diff
check "/usr/lib/cuttlefish-common unchanged (names, types, modes, owners, sizes, inodes, mtimes, links, capabilities)" \
  test ! -s /out/common.diff
cat /out/common.diff
verify_all end

echo "failures: $failures"
exit "$failures"
