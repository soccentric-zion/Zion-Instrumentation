#!/bin/sh
# Container entry point: install the suite the way the Yocto recipe does, then
# hand over to systemd.
set -eu
[ -e /etc/instrumentation ] && exec /lib/systemd/systemd --log-target=journal # started again
S=/src
B=${BUILD_DIR:-/src/build-host-debug}
BOARD=zynq-ultrascale

# Users that other recipes create before this package is installed.
groupadd -r webconfig && useradd -r -g webconfig -M -s /usr/sbin/nologin webconfig
groupadd -r zion-ota

for d in istate networkd monitord hardware faults alarms logmanager telemetry ota backup; do
    install -m 0755 "$B/daemons/$d/$d" "/usr/bin/instr-$d"
done
for t in "$B"/tools/*_ctrl; do install -m 0755 "$t" /usr/bin/; done
install -m 0644 "$S"/system/systemd/*.service /usr/lib/systemd/system/
install -D -m 0755 "$S/system/libexec/instr-factory-reset" /usr/libexec/instr-factory-reset
install -D -m 0644 "$S/system/sysusers.d/instrumentation.conf" /etc/sysusers.d/instrumentation.conf
install -D -m 0644 "$S/system/tmpfiles.d/instrumentation.conf" /usr/lib/tmpfiles.d/instrumentation.conf
if [ -d "$S/system/polkit-1" ]; then
    install -m 0644 "$S"/system/polkit-1/rules.d/*.rules /usr/share/polkit-1/rules.d/
fi
install -d /etc/instrumentation /usr/share/instrumentation/catalog
for f in devices capabilities resource-profile; do
    install -m 0644 "$S/descriptors/$f-$BOARD.yaml" "/etc/instrumentation/$f.yaml"
done
install -m 0644 "$S/catalog/fault-rules.yaml" /etc/instrumentation/
install -m 0644 "$S/catalog/alarms.yaml" /usr/share/instrumentation/catalog/
cp -r "$S/system/defaults" "$S/schemas" /usr/share/instrumentation/
mkdir -p /pst

# systemd-sysusers.service does this on a device's first boot.
systemd-sysusers
for d in istate networkd monitord hardware faults alarms logmanager telemetry ota backup; do
    ln -sf "/usr/lib/systemd/system/instr-$d.service" "/etc/systemd/system/multi-user.target.wants/instr-$d.service"
done
exec /lib/systemd/systemd --log-target=journal
