#!/bin/bash
# Boots the shipped units under a real systemd in a container and checks them:
# all ten daemons active with no restarts, socket and file ownership, polkit
# decisions, and recovery after istate or a spoke is killed. Needs Docker and
# a finished `make build`. The container is not privileged beyond SYS_ADMIN
# and NET_ADMIN in its own namespaces.
#
#   test/device/run.sh [container-name]
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
NAME=${1:-instr-device-test-$$}
IMAGE=instr-device-test
fails=0

docker build -q -t "$IMAGE" "$ROOT/test/device" >/dev/null
trap 'docker rm -f "$NAME" >/dev/null 2>&1' EXIT
docker run -d --name "$NAME" --cgroupns=private --cap-add SYS_ADMIN --cap-add NET_ADMIN \
    --security-opt apparmor=unconfined --security-opt seccomp=unconfined --security-opt writable-cgroups=true \
    --tmpfs /run --tmpfs /run/lock --tmpfs /tmp -v "$ROOT":/src:ro "$IMAGE" >/dev/null

in_c() { docker exec "$NAME" "$@"; }
check() { # description, command...
    local what=$1; shift
    if "$@" >/dev/null 2>&1; then echo "ok    $what"; else echo "FAIL  $what"; fails=$((fails + 1)); fi
}
refuse() { local what=$1; shift; if "$@" >/dev/null 2>&1; then echo "FAIL  $what"; fails=$((fails + 1)); else echo "ok    $what"; fi; }
wait_for() { # seconds, command...
    local n=$1; shift
    for _ in $(seq "$n"); do "$@" >/dev/null 2>&1 && return 0; sleep 1; done
    return 1
}
SPOKES="networkd monitord hardware faults alarms logmanager telemetry ota backup"
all_active() { local d; for d in istate $SPOKES; do in_c systemctl is-active --quiet "instr-$d" || return 1; done; }
all_ready() { [ "$(in_c istate_ctrl spokes 2>/dev/null | grep -o '"state": *"ready"' | wc -l)" = 9 ]; }
as() { local u=$1; shift; in_c setpriv --reuid "$u" --regid instr --init-groups "$@"; }

check "all ten units become active" wait_for 60 all_active
check "all nine spokes are ready" wait_for 60 all_ready
said() { # pattern in what the running istate has logged since it started
    local log
    log=$(in_c sh -c 'journalctl --no-pager -o cat _SYSTEMD_INVOCATION_ID=$(systemctl show -p InvocationID --value instr-istate)')
    grep -q "INFO istate" <<<"$log" || { echo "FAIL  no istate log to check"; fails=$((fails + 1)); }
    grep -q "$1" <<<"$log"
}
refuse "a first boot reports no unclean shutdown" said "not clean"
refuse "a first boot reports no enrollment or identity trouble" said "enrollment\|no device identity"
check "without an EEPROM the device has a generated id" said "device gen-[0-9a-f]\{16\} "
sleep 10
for d in istate $SPOKES; do
    n=$(in_c systemctl show -p NRestarts --value "instr-$d")
    check "instr-$d has not restarted ($n)" test "$n" = 0
done
check "systemd-analyze verify" in_c sh -c 'out=$(systemd-analyze verify /usr/lib/systemd/system/instr-*.service 2>&1 | grep instr-); test -z "$out"'
check "no file in /pst is group- or world-accessible" in_c sh -c 'test -z "$(find /pst -type f -perm /077)"'
check "socket directory" in_c sh -c 'test "$(stat -c "%a %U %G" /run/instrumentation)" = "1775 instr-istate instr"'
for d in $SPOKES; do
    check "$d.sock ownership" in_c sh -c "test \"\$(stat -c '%a %U %G' /run/instrumentation/$d.sock)\" = '660 instr-$d instr-istate'"
    check "$d-ctrl.sock ownership" in_c sh -c "test \"\$(stat -c '%a %U' /run/instrumentation/$d-ctrl.sock)\" = '600 instr-$d'"
done
check "configuration.sock ownership" in_c sh -c 'test "$(stat -c "%a %U %G" /run/instrumentation/configuration.sock)" = "660 instr-istate instr-config"'
check "application.sock ownership" in_c sh -c 'test "$(stat -c "%a %U %G" /run/instrumentation/application.sock)" = "660 instr-istate instr-apps"'
check "webconfig may open configuration.sock" in_c setpriv --reuid webconfig --regid webconfig --init-groups test -w /run/instrumentation/configuration.sock
refuse "a spoke may not open configuration.sock" as instr-alarms test -w /run/instrumentation/configuration.sock
refuse "a spoke may not open another's socket" as instr-alarms test -w /run/instrumentation/ota.sock
refuse "a spoke may not read another's state" as instr-alarms ls /pst/state/ota

S="systemctl --no-ask-password --no-block"
check "polkit: istate may restart a spoke" as instr-istate $S restart instr-telemetry.service
refuse "polkit: istate may not touch dbus.service" as instr-istate $S restart dbus.service
refuse "polkit: istate may not enter rescue mode" as instr-istate $S start rescue.target
refuse "polkit: networkd may not reboot" as instr-networkd $S start reboot.target
refuse "polkit: networkd may not power off" as instr-networkd $S start poweroff.target
refuse "polkit: a spoke may not restart another" as instr-alarms $S restart instr-telemetry.service
refuse "polkit: networkd may not restart istate" as instr-networkd $S restart instr-istate.service

check "all ready again after the restart" wait_for 60 all_ready
in_c systemctl kill -s KILL instr-istate.service
sleep 3
check "all nine spokes re-attach after istate is killed" wait_for 60 all_ready
check "a killed istate is reported" said "not clean"
in_c systemctl kill -s KILL instr-monitord.service
sleep 1
check "a killed spoke comes back" wait_for 60 all_ready
start=$(date +%s)
in_c systemctl restart instr-istate.service
check "istate stops and starts promptly with spokes attached" test $(($(date +%s) - start)) -lt 12
check "all ready after istate restarts" wait_for 60 all_ready
check "no spoke was restarted by any of it" in_c sh -c 'for d in networkd hardware faults alarms logmanager ota backup; do test "$(systemctl show -p NRestarts --value instr-$d)" = 0 || exit 1; done'

# System reset, without the restart: every daemon's own state goes, HQ's pairing stays.
in_c sh -c 'install -d -o webconfig -m 0700 /pst/webconfig; echo x >/pst/webconfig/accounts; echo x >/pst/backup/backup-1.abk; echo k >/pst/system/istate/hq-link.yaml; systemctl stop "instr-*.service"; for d in /pst/state/*; do echo x >"$d/left-over"; done; echo "{\"actor\":\"test\"}" >/pst/system/.system-reset; chown instr-istate:instr /pst/system/.system-reset'
check "system reset unit succeeds" in_c systemctl start instr-factory-reset.service
check "system reset clears every daemon's state" in_c sh -c 'test -z "$(find /pst/state -name left-over)" && test ! -e /pst/system/.schema-version'
check "system reset keeps pairing, accounts and backups" in_c test -s /pst/system/istate/hq-link.yaml -a -s /pst/webconfig/accounts -a -s /pst/backup/backup-1.abk
for d in istate $SPOKES; do in_c systemctl start "instr-$d.service"; done
check "all ready after a system reset" wait_for 60 all_ready
check "the system reset is reported" said "system reset done, ordered by test"
in_c rm -f /pst/system/istate/hq-link.yaml

# Factory reset, without the restart: stop everything, run the unit, start again.
in_c sh -c 'install -d -o webconfig -m 0700 /pst/webconfig; echo x >/pst/webconfig/accounts; echo x >/pst/backup/backup-1.abk; echo id >/pst/machine-id; echo k >/pst/system/istate/hq-link.yaml; touch /pst/system/.factory-reset; systemctl stop "instr-*.service"'
check "factory reset unit succeeds" in_c systemctl start instr-factory-reset.service
check "factory reset clears pairing, accounts, backups and state" in_c sh -c 'test -z "$(ls -A /pst/system /pst/webconfig /pst/backup /pst/state/* | grep -v "^/\|^$")"'
check "factory reset keeps the identity and the directories' owners" in_c sh -c 'test -s /pst/machine-id && test "$(stat -c %U /pst/webconfig /pst/backup /pst/state/ota | xargs)" = "webconfig instr-backup instr-ota"'
for d in istate $SPOKES; do in_c systemctl start "instr-$d.service"; done
check "all ready after a factory reset" wait_for 60 all_ready

# Last: these end the container's systemd.
if [ "$fails" = 0 ]; then
    check "polkit: istate may power off" as instr-istate $S start poweroff.target
    check "the device goes down" wait_for 30 sh -c "[ \"\$(docker inspect -f '{{.State.Running}}' $NAME)\" = false ]"
    docker start "$NAME" >/dev/null
    check "all ready after a cold start" wait_for 90 all_ready
    refuse "a clean stop is not reported as unclean" said "not clean"
    docker kill "$NAME" >/dev/null
    docker start "$NAME" >/dev/null
    check "all ready after a power cut" wait_for 90 all_ready
    check "a power cut is reported" said "not clean"
    check "polkit: istate may reboot" as instr-istate $S start reboot.target
fi

if [ "$fails" -gt 0 ]; then
    in_c systemctl --no-pager list-units --all 'instr-*' || true
    in_c journalctl --no-pager -p warning -n 60 || true
    echo "$fails check(s) failed"
    exit 1
fi
echo "all checks passed"
