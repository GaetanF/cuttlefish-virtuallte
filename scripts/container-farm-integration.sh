#!/bin/bash
# Runs inside a plain debian:<release> container as root (see
# scripts/farm-integration.sh). Release binaries in /build (read-only),
# evidence in /out. Every check prints "PASS <what>" or "FAIL <what>"; the
# exit status is the number of failures (0: all passed).
set -uo pipefail

failures=0
pass() { echo "PASS $*"; }
fail() { echo "FAIL $*"; failures=$((failures + 1)); }
check() {  # check <what> <command...>: passes when the command succeeds
  local what=$1
  shift
  if "$@"; then pass "$what"; else fail "$what"; fi
}
denied() {  # denied <what> <command...>: passes when the command fails for
  # want of permission (EACCES or EPERM), not for any other reason
  local what=$1 err
  shift
  if err=$("$@" 2>&1); then
    fail "$what (it succeeded)"
  elif grep -qE "Permission denied|Operation not permitted" <<<"$err"; then
    pass "$what"
  else
    fail "$what (failed otherwise: $err)"
  fi
}
as_farmer() {
  runuser -u farmer -- env -i PATH=/usr/bin:/bin HOME=/home/farmer \
    USER=farmer LOGNAME=farmer "$@"
}
give_back() {
  [[ -n "${CFVL_OUT_OWNER:-}" ]] && chown -R "$CFVL_OUT_OWNER" /out
}
trap give_back EXIT

exec > >(tee /out/integration.log) 2>&1

# --- The official packages, from the Cuttlefish APT repository.
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq ca-certificates curl gnupg libcap2-bin >/dev/null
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
common=/usr/lib/cuttlefish-common

# Names, types, modes, owners, sizes, inodes, mtimes, link targets, and
# file capabilities (dpkg -V compares checksums only: not modes, owners or
# capabilities).
listing() {
  find "$common" -printf '%P %y %m %u:%g %s %i %T@ %l\n' | sort
  getcap -r "$common" 2>/dev/null | sort
}
dpkg -V cuttlefish-base cuttlefish-user > /out/dpkg-V-baseline.txt 2>&1
check "dpkg -V is clean right after installation" \
  test ! -s /out/dpkg-V-baseline.txt
listing > /out/common-before.txt
check "the listing has cvdalloc's file capabilities" \
  grep -q "^$common/bin/cvdalloc cap_.*net_admin" /out/common-before.txt

# --- Our files, as the package installs them: the release dispatchers, our
# programs (stand-ins: the generator only hashes them), the generator.
prefix=/usr/lib/cuttlefish-virtuallte
install -d -m 0755 "$prefix/dispatch" "$prefix/bin" "$prefix/compat" \
  /etc/cuttlefish-virtuallte
install -m 0644 /build/compat/manifest.json "$prefix/compat/"
install -m 0755 /build/dispatch/modem_simulator /build/dispatch/webRTC \
  "$prefix/dispatch/"
for p in modem_simulator webRTC; do
  printf '#!/bin/sh\necho "our %s"\n' "$p" > "$prefix/bin/$p"
  chmod 0755 "$prefix/bin/$p"
done
install -m 0755 /build/farm/cuttlefish-virtuallte-farm /usr/bin/

# --- An ordinary user, as the lab's.
getent group kvm >/dev/null || groupadd --system kvm
useradd -m -s /bin/bash -G cvdnetwork,kvm farmer

# --- A host package as cvd fetch leaves it (synthetic: Android's files
# stand-ins, the marker), owned by the user.
pkg=/home/farmer/fetched
as_farmer bash -c "
  set -e
  mkdir -p $pkg/bin $pkg/etc/modem_simulator/files $pkg/lib64 \
    $pkg/usr/share/webrtc/assets
  for b in run_cvd modem_simulator webRTC assemble_cvd cvd_internal_start \
           launch_cvd process_sandboxer; do
    printf '#!/bin/sh\necho android %s\n' \$b > $pkg/bin/\$b
    chmod 0755 $pkg/bin/\$b
  done
  echo 'symlinks { link_name: \"bin/modem_simulator\" }' \
    > $pkg/etc/debian_substitution_marker
  echo '<android/>' > $pkg/etc/modem_simulator/files/iccprofile_for_sim0.xml
  echo android > $pkg/lib64/libandroid.so
  ln -s libandroid.so $pkg/lib64/libalias.so
  echo android > $pkg/usr/share/webrtc/assets/android.js
"
package_manifest() {
  (cd "$pkg" && find . -printf '%P %y %m %s %l\n' | sort
   find . -type f -exec sha256sum {} + | sort -k2)
}
package_manifest > /out/package-before.txt

# --- The generator refuses root.
out=$(cuttlefish-virtuallte-farm create --host-package "$pkg" 2>&1)
status=$?
echo "$out"
check "the generator refuses root" test "$status" = 1
check "root's refusal says so" grep -q "refusing to run as root" <<<"$out"

# --- The farm, as the user.
farm=$(as_farmer cuttlefish-virtuallte-farm create --host-package "$pkg")
check "the user makes a farm" test -n "$farm"
echo "farm: $farm"
farms=$(dirname "$farm")
check "the farm is under the user's XDG data directory" \
  test "$farms" = /home/farmer/.local/share/cuttlefish-virtuallte/farms
check "the farm is the user's, mode 0500" \
  test "$(stat -c '%U %a' "$farm")" = "farmer 500"
check "its bin/ is the user's, mode 0700" \
  test "$(stat -c '%U %a' "$farm/bin")" = "farmer 700"
check "no etc/debian_substitution_marker in the farm" \
  test ! -e "$farm/etc/debian_substitution_marker" -a \
       ! -L "$farm/etc/debian_substitution_marker"
check "bin/modem_simulator is the dispatcher" \
  test "$(readlink "$farm/bin/modem_simulator")" = "$prefix/dispatch/modem_simulator"
check "bin/webRTC is the dispatcher" \
  test "$(readlink "$farm/bin/webRTC")" = "$prefix/dispatch/webRTC"
check "bin/run_cvd is cuttlefish-base's" \
  test "$(readlink "$farm/bin/run_cvd")" = "$common/bin/run_cvd"
check "bin/process_sandboxer stays the host package's" \
  test "$(readlink "$farm/bin/process_sandboxer")" = "$pkg/bin/process_sandboxer"
cat "$farm/.cfvl/farm.json" | tee /out/farm.json
check "farm.json records cuttlefish-base $version" \
  grep -q "\"cuttlefish_base_version\": \"$version\"" "$farm/.cfvl/farm.json"
again=$(as_farmer cuttlefish-virtuallte-farm create --host-package "$pkg")
check "a second create reuses the farm" test "$again" = "$farm"
check "verify passes on the new farm" \
  as_farmer cuttlefish-virtuallte-farm verify "$farm"
farm_listing() {
  (cd "$farm" && find . -printf '%P %y %m %u %i %l\n' | sort)
}
farm_listing > /out/farm-before.txt

# --- Parity with cvd's own substitution: real cvd start on a copy of the
# host package (it substitutes before it needs any image).
as_farmer mkdir -p /home/farmer/product
oracle=/home/farmer/oracle
as_farmer cp -a "$pkg" "$oracle"
run_cvd_start() {  # run_cvd_start <host path> <log> [cvd create flags]
  local host_path=$1 log=$2
  shift 2
  as_farmer bash -c "cd /home/farmer && cvd create --host_path=$host_path \
    --product_path=/home/farmer/product $*" > "$log" 2>&1
  echo "cvd create --host_path=$host_path $*: exit $?" >> "$log"
}
run_cvd_start "$oracle" /out/cvd-oracle.log
tail -5 /out/cvd-oracle.log
check "cvd substituted the oracle copy (bin/cvdalloc linked)" \
  test "$(readlink "$oracle/bin/cvdalloc")" = "$common/bin/cvdalloc"
parity=0
while IFS= read -r rel; do
  [[ "$rel" == etc/debian_substitution_marker ]] && continue
  [[ "$rel" == bin/modem_simulator || "$rel" == bin/webRTC ]] && continue
  [[ "$rel" == bin/cvdalloc.tmp_* ]] && continue
  a=$(readlink -f "$oracle/$rel")
  a=${a/#$oracle\//$pkg/}
  b=$(readlink -f "$farm/$rel")
  if [[ "$a" != "$b" ]]; then
    echo "parity: $rel: cvd $a, farm $b"
    parity=$((parity + 1))
  fi
done < <(cd "$oracle" && find . -mindepth 1 ! -type d -printf '%P\n' | sort)
check "every file of cvd's substitution resolves as in the farm" \
  test "$parity" = 0
diff <(cd "$oracle" && find . -mindepth 1 -type d -printf '%P\n' | sort) \
     <(cd "$farm" && find . -mindepth 1 -type d ! -path './.cfvl' -printf '%P\n' | sort) \
  > /out/parity-dirs.diff
check "the same directories" test ! -s /out/parity-dirs.diff
diff <(cd "$oracle" && find . -mindepth 1 ! -type d ! -name 'cvdalloc.tmp_*' \
         ! -path ./etc/debian_substitution_marker -printf '%P\n' | sort) \
     <(cd "$farm" && find . -mindepth 1 ! -type d ! -path './.cfvl/*' -printf '%P\n' | sort) \
  > /out/parity-files.diff
check "the same files" test ! -s /out/parity-files.diff
as_farmer cvd reset -y > /out/cvd-reset-oracle.log 2>&1

# --- cvd's write paths through the farm: cvd create/start as the user
# (cvd start replaces bin/cvdalloc, then runs cvd_internal_start and
# assemble_cvd from the farm, which fail for want of images), then cvd rm.
cvdalloc_before=$(stat -c %i "$farm/bin/cvdalloc")
run_cvd_start "$farm" /out/cvd-farm.log
tail -15 /out/cvd-farm.log
check "cvd start replaced the farm's bin/cvdalloc (a new link)" \
  test "$(stat -c %i "$farm/bin/cvdalloc")" != "$cvdalloc_before"
check "... with the same target" \
  test "$(readlink "$farm/bin/cvdalloc")" = "$common/bin/cvdalloc"
check "assemble_cvd ran from the farm (it stopped at its image check)" \
  grep -q "AssembleCvdMain" /out/cvd-farm.log
check "verify passes after cvd start relinked bin/cvdalloc" \
  as_farmer cuttlefish-virtuallte-farm verify "$farm"
groups_dirs=$(find /var/tmp/cvd /tmp/cvd -path '*/artifacts/host_tools' 2>/dev/null)
echo "group host_tools links: $groups_dirs"
check "cvd create made a group whose host_tools leads to the farm" \
  test -n "$groups_dirs" -a "$(readlink -f $groups_dirs)" = "$farm"
out=$(as_farmer cuttlefish-virtuallte-farm gc)
echo "$out"
check "gc keeps the farm of an existing group" \
  grep -q "kept $(basename "$farm"): a cvd group uses it" <<<"$out"
as_farmer cvd reset -y > /out/cvd-reset-farm.log 2>&1
check "cvd reset left the farm alone (its host_tools link removed, not followed)" \
  test -e "$farm/bin/modem_simulator" -a -e "$farm/.cfvl/farm.json"
diff <(grep -v '^bin/cvdalloc ' /out/farm-before.txt) \
     <(farm_listing | grep -v '^bin/cvdalloc ' | grep -v '^bin/cvdalloc.tmp_') \
  > /out/farm-after-cvd.diff
check "the farm is unchanged but bin/cvdalloc" test ! -s /out/farm-after-cvd.diff

# --- Writes a user could attempt through the farm.
denied "append to bin/run_cvd (cuttlefish-base's)" \
  as_farmer sh -c "echo x >> $farm/bin/run_cvd"
denied "truncate etc/.../iccprofile_for_sim0.xml (cuttlefish-base's)" \
  as_farmer sh -c ": > $farm/etc/modem_simulator/files/iccprofile_for_sim0.xml"
denied "chmod bin/run_cvd's target through the farm" \
  as_farmer chmod 0777 "$farm/bin/run_cvd"
denied "create a file in the farm's etc/" \
  as_farmer touch "$farm/etc/new"
denied "replace the farm's etc/ entries" \
  as_farmer ln -sfn /bin/true "$farm/etc/modem_simulator"
check "replacing bin/run_cvd in the farm replaces only the link" \
  as_farmer ln -sfn /bin/true "$farm/bin/run_cvd"
check "... and cuttlefish-base's run_cvd is still a file" \
  test -f "$common/bin/run_cvd" -a ! -L "$common/bin/run_cvd"
repaired=$(as_farmer cuttlefish-virtuallte-farm create --host-package "$pkg")
check "create remakes the damaged, unused farm in place" \
  test "$repaired" = "$farm" -a "$(readlink "$farm/bin/run_cvd")" = "$common/bin/run_cvd"

# --- A native instance's dispatch through the farm.
out=$(as_farmer env CUTTLEFISH_INSTANCE=1 "$farm/bin/modem_simulator" --help 2>&1 | head -5)
echo "$out"
check "the dispatcher executes cuttlefish-base's modem_simulator" \
  grep -q "Flags from cuttlefish/host/commands/modem_simulator/main.cpp" <<<"$out"

# --- cvd's development-only substitutions relink the farm's dispatchers
# (the real cvd); the dispatcher left and verify catch it.
dispatch_error() {  # dispatch_error <program>: what the dispatcher says
  as_farmer env CUTTLEFISH_INSTANCE=1 "$farm/bin/$1" --help 2>&1 | head -3
}
run_cvd_start "$farm" /out/cvd-host-substitutions.log \
  --host_substitutions=bin/modem_simulator
check "cvd --host_substitutions=bin/modem_simulator relinked the farm's modem" \
  test "$(readlink "$farm/bin/modem_simulator")" = "$common/bin/modem_simulator"
out=$(dispatch_error webRTC)
echo "$out"
check "the webRTC dispatcher refuses, naming the cause" \
  grep -q "bin/modem_simulator leads to $common/bin/modem_simulator.*--host_substitutions" <<<"$out"
out=$(as_farmer cuttlefish-virtuallte-farm verify "$farm" 2>&1)
status=$?
echo "$out"
check "verify fails on the relinked farm, naming the cause" \
  test "$status" = 1 -a -n "$(grep "LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE" <<<"$out")"
as_farmer cvd reset -y > /dev/null 2>&1
check "create repairs the relinked farm once no group uses it" \
  test "$(as_farmer cuttlefish-virtuallte-farm create --host-package "$pkg")" = "$farm" \
       -a "$(readlink "$farm/bin/modem_simulator")" = "$prefix/dispatch/modem_simulator"
echo 'symlinks { link_name: "bin/webRTC" }' > /tmp/local-marker
chmod 0644 /tmp/local-marker
runuser -u farmer -- env -i PATH=/usr/bin:/bin HOME=/home/farmer USER=farmer \
  LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE=/tmp/local-marker \
  bash -c "cd ~ && cvd create --host_path=$farm --product_path=/home/farmer/product" \
  > /out/cvd-local-marker.log 2>&1
check "LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE relinked the farm's webRTC" \
  test "$(readlink "$farm/bin/webRTC")" = "$common/bin/webRTC"
out=$(dispatch_error modem_simulator)
echo "$out"
check "the modem dispatcher refuses, naming the cause" \
  grep -q "bin/webRTC leads to $common/bin/webRTC.*LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE" <<<"$out"
check "verify fails on it too" \
  test "$(as_farmer cuttlefish-virtuallte-farm verify "$farm" >/dev/null 2>&1; echo $?)" = 1
as_farmer cvd reset -y > /dev/null 2>&1
as_farmer cuttlefish-virtuallte-farm create --host-package "$pkg" > /dev/null
check "verify passes on the repaired farm" \
  as_farmer cuttlefish-virtuallte-farm verify "$farm"

# --- A host package without the marker: official_root is the package.
pkg2=/home/farmer/fetched-unmarked
as_farmer cp -a "$pkg" "$pkg2"
as_farmer rm "$pkg2/etc/debian_substitution_marker"
farm2=$(as_farmer cuttlefish-virtuallte-farm create --host-package "$pkg2")
check "a farm of an unmarked host package" test -n "$farm2" -a "$farm2" != "$farm"
check "... mirrors the package (official_root)" \
  grep -q "\"official_root\": \"$pkg2\"" "$farm2/.cfvl/farm.json"
check "... its bin/run_cvd is the package's" \
  test "$(readlink "$farm2/bin/run_cvd")" = "$pkg2/bin/run_cvd"
check "... its bin/cvdalloc is cuttlefish-base's" \
  test "$(readlink "$farm2/bin/cvdalloc")" = "$common/bin/cvdalloc"
check "... its dispatchers are linked" \
  test "$(readlink "$farm2/bin/webRTC")" = "$prefix/dispatch/webRTC"
check "... and verify passes" as_farmer cuttlefish-virtuallte-farm verify "$farm2"

listing > /out/common-after.txt
diff /out/common-before.txt /out/common-after.txt > /out/common.diff
check "/usr/lib/cuttlefish-common unchanged (names, types, modes, owners, sizes, inodes, mtimes, links)" \
  test ! -s /out/common.diff
package_manifest > /out/package-after.txt
diff /out/package-before.txt /out/package-after.txt > /out/package.diff
check "the host package unchanged" test ! -s /out/package.diff
dpkg -V cuttlefish-base cuttlefish-user > /out/dpkg-V-after-writes.txt 2>&1
check "dpkg -V cuttlefish-base cuttlefish-user reports nothing" \
  test ! -s /out/dpkg-V-after-writes.txt

# --- A reinstalled cuttlefish-base: new inodes, a stale farm.
inode_before=$(stat -c %i "$common/bin/modem_simulator")
apt-get install -y -qq --reinstall "cuttlefish-base=$version" \
  > /out/apt-reinstall.log 2>&1
check "the reinstall gave modem_simulator a new inode" \
  test "$(stat -c %i "$common/bin/modem_simulator")" != "$inode_before"
out=$(as_farmer env CUTTLEFISH_INSTANCE=1 "$farm/bin/modem_simulator" 2>&1)
echo "$out"
check "the dispatcher refuses the stale farm explicitly" \
  grep -q "dispatcher: ERROR: farm built for another cuttlefish-base; stop the whole group and refresh its farm (cvd-virtuallte refresh)" <<<"$out"
check "... telling how to refresh it, keeping the group's data" \
  grep -q "the group keeps its data" <<<"$out"
out=$(as_farmer cuttlefish-virtuallte-farm verify "$farm" 2>&1)
echo "$out"
check "verify reports the stale farm" \
  grep -q "farm built for another cuttlefish-base" <<<"$out"
out=$(as_farmer cuttlefish-virtuallte-farm refresh "$farm" 2>&1)
echo "$out"
check "refresh makes the stale farm current, at the same path" \
  grep -qx "$farm: refreshed" <<<"$out"
check "... it verifies" as_farmer cuttlefish-virtuallte-farm verify "$farm"
check "... and the dispatcher runs from it again (no stale-farm error)" \
  bash -c "$(declare -f as_farmer); ! as_farmer env CUTTLEFISH_INSTANCE=1 '$farm/bin/modem_simulator' 2>&1 | grep -q 'farm built for another'"
new_farm=$(as_farmer cuttlefish-virtuallte-farm create --host-package "$pkg")
check "create makes a new farm for the reinstalled base" \
  test -n "$new_farm" -a "$new_farm" != "$farm"
out=$(as_farmer cuttlefish-virtuallte-farm gc)
echo "$out"
check "gc removes the old farm, no group using either" \
  grep -q "removed $(basename "$farm")" <<<"$out"
check "... the unmarked package's farm" \
  grep -q "removed $(basename "$farm2")" <<<"$out"
check "... and the new one too (nothing uses it)" \
  grep -q "removed $(basename "$new_farm")" <<<"$out"
check "nothing outside the farms directory was removed" \
  test -f "$common/bin/run_cvd" -a -f "$pkg/bin/run_cvd" -a \
       -x "$prefix/dispatch/modem_simulator"
dpkg -V cuttlefish-base cuttlefish-user > /out/dpkg-V-final.txt 2>&1
check "dpkg -V cuttlefish-base cuttlefish-user reports nothing at the end" \
  test ! -s /out/dpkg-V-final.txt

echo "failures: $failures"
exit "$failures"
