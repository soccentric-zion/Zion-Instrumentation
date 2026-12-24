#!/bin/bash
# Runs the daemons of a simulated device and restarts whatever dies, as systemd does.
#   device.sh BUILD_DIR ROOT
B=$1/daemons R=$2
keep() { while :; do "$@"; echo "[$1 ended with $?]" >&2; sleep 0.3; done; }
keep "$1/test/fake_ota_agent" "$R/run/zion-ota/agent.sock" &
keep "$B/istate/istate" --root "$R" --platform simulated &
for d in alarms backup faults monitord ota telemetry; do
    keep "$B/$d/$d" --root "$R" --platform simulated &
done
wait
