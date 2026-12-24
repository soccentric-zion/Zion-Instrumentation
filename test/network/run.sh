#!/bin/bash
# Applies settings through istate and instr-networkd to a real systemd-networkd
# and nftables, and looks at the result from the kernel and from the other end
# of the cable. Needs Docker and a finished `make build`. Nothing of the host
# is touched: the container has its own network, host name and time zone, and
# cannot set the clock. The host kernel needs nf_tables, bonding and wireguard.
#
#   test/network/run.sh [container-name]     KEEP=1 leaves the container running
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
NAME=${1:-instr-network-test-$$}
IMAGE=instr-network-test
fails=0
exec 3>&1

docker build -q -t "$IMAGE" "$ROOT/test/network" >/dev/null
[ -n "${KEEP:-}" ] || trap 'docker rm -f "$NAME" >/dev/null 2>&1' EXIT
docker run -d --name "$NAME" --network none --cgroupns=private --cap-add SYS_ADMIN --cap-add NET_ADMIN --cap-add NET_RAW \
    --security-opt apparmor=unconfined --security-opt seccomp=unconfined --security-opt writable-cgroups=true \
    --tmpfs /run --tmpfs /run/lock --tmpfs /tmp -v "$ROOT":/src:ro "$IMAGE" >/dev/null

c() { timeout 60 docker exec "$NAME" "$@"; }
check() { local what=$1; shift; if "$@" >/dev/null 2>&1; then echo "ok    $what"; else echo "FAIL  $what"; fails=$((fails + 1)); fi; }
refuse() { local what=$1; shift; if "$@" >/dev/null 2>&1; then echo "FAIL  $what"; fails=$((fails + 1)); else echo "ok    $what"; fi; }
wait_for() { local n=$1; shift; for _ in $(seq $((n * 4))); do "$@" >/dev/null 2>&1 && return 0; sleep 0.25; done; return 1; }

addr() { c ip -4 -br addr show dev "$1" | grep -q "$2"; }
lan() { c ip netns exec lan "$@"; }
reachable() { lan nc -z -w 2 "$1" "$2"; }
filtered() { ! lan nc -z -w 2 "$1" "$2" 2>&1; }
applied() { c network_ctrl status | tr -d ' \n' | grep -q '"ok":true'; }
json() { python3 -c 'import json,sys; print(json.dumps({"daemon": "networkd", "yaml": sys.stdin.read()}))'; }
set_config() { json | { read -r args; c istate_ctrl config-set "$args"; }; }          # YAML on stdin
change_id() { grep -o '"change_id": *"[0-9a-f]*"' | grep -o '[0-9a-f]\{16\}'; }
confirm() { c istate_ctrl config-confirm "{\"change_id\":\"$1\"}"; }
events() { c sh -c 'wc -l < /tmp/link-events'; }
no_event_since() { sleep 3; test "$(events)" = "$1" || { c tail -n "+$(($1 + 1))" /tmp/link-events | sed "s/^/      /" >&3; return 1; }; }

check "the LAN gives end0 an address before anything of ours runs" wait_for 60 addr end0 10.50.0.1
check "istate and networkd are up" wait_for 60 c systemctl is-active instr-istate instr-networkd
check "the defaults are applied" wait_for 60 applied
docker exec -d "$NAME" sh -c 'exec ip monitor link address > /tmp/link-events 2>&1'

echo "-- defaults (G12)"
check "end0 has its lease" addr end0 10.50.0.1
check "the VLAN of the image has its lease" wait_for 20 addr eth-vlan10 10.51.0.1
check "no file replaces those of the image" c sh -c '! ls /run/systemd/network/00-zion-*'
check "the firewall is loaded" c sh -c 'nft list table inet zion | grep -q "policy drop"'
for p in 80 8081; do docker exec -d "$NAME" nc -lk "$p"; done
IP=$(c ip -4 -br addr show dev end0 | grep -o '10\.50\.0\.[0-9]*')
check "the web port is open" wait_for 5 reachable "$IP" 80
check "other ports are filtered" filtered "$IP" 8081
check "SSH is off" filtered "$IP" 22
check "ping is answered" lan ping -c 1 -W 2 "$IP"
before=$(events)
c network_ctrl apply-plan >/dev/null
check "applying again touches no link" no_event_since "$before"
before=$(events)
c systemctl restart instr-networkd
check "settings are back after a restart of networkd" wait_for 30 applied
check "the restart touches no link" no_event_since "$before"

echo "-- static address, confirmed (G07 G08)"
static='confirm_window_s: 15
interfaces:
  - {name: end0, type: ethernet, ipv4: {method: static, addresses: [10.50.0.7/24], gateway: 10.50.0.1}, ipv6: {method: disabled}}
  - {name: eth-vlan10, type: vlan, metric: 110, required_for_online: false, vlan: {id: 10, parent: end0}}'
id=$(set_config <<<"$static" | change_id)
check "the change waits for a confirmation" test -n "$id"
check "end0 has the static address" wait_for 10 addr end0 10.50.0.7/24
check "the lease is gone" c sh -c '! ip -4 addr show dev end0 | grep -q "10.50.0.1[0-9][0-9]/"'
check "the default route is set" c sh -c 'ip route | grep -q "default via 10.50.0.1 dev end0"'
check "the VLAN survived" addr eth-vlan10 10.51.0.1
check "the device answers at the new address" wait_for 5 reachable 10.50.0.7 80
check "it can be confirmed" wait_for 10 confirm "$id"
sleep 18
check "a confirmed change stays" addr end0 10.50.0.7/24

echo "-- not confirmed (G08)"
id=$(printf 'firewall: {rules: [{action: allow, protocol: tcp, ports: "8081", source: 10.50.0.0/24}]}\n' | set_config | change_id)
check "the new rule is in force" wait_for 10 reachable 10.50.0.7 8081
check "without confirmation it is undone" wait_for 25 filtered 10.50.0.7 8081
refuse "it cannot be confirmed any more" confirm "$id"

echo "-- power cut in the window (G08)"
printf 'interfaces: [{name: end0, type: ethernet, ipv4: {method: static, addresses: [10.50.0.9/24]}}]\n' | set_config >/dev/null
check "the change is in force" wait_for 10 addr end0 10.50.0.9/24
c systemctl kill -s KILL instr-istate instr-networkd
c systemctl stop instr-istate instr-networkd
c sh -c 'rm -rf /run/systemd/network/00-zion-* /run/zion-net/*; systemd-tmpfiles --create instrumentation.conf; nft delete table inet zion; networkctl reload'
c systemctl start instr-istate instr-networkd
check "the previous settings are back" wait_for 40 addr end0 10.50.0.7/24
check "the unconfirmed address is gone" c sh -c '! ip addr show dev end0 | grep -q 10.50.0.9'
check "the VLAN of the image is back" wait_for 20 addr eth-vlan10 10.51.0.1

echo "-- bond, bridge, VLAN, WireGuard"
id=$(set_config <<'Y' | change_id
interfaces:
  - {name: end0, type: ethernet, ipv4: {method: static, addresses: [10.50.0.7/24]}}
  - {name: bond0, type: bond, ipv4: {method: static, addresses: [10.60.0.2/24]}, bond: {mode: active-backup, members: [end1], primary: end1}}
  - {name: br0, type: bridge, ipv4: {method: static, addresses: [10.61.0.2/24]}, bridge: {members: [end2, lan77]}}
  - {name: lan77, type: vlan, ipv4: {method: disabled}, ipv6: {method: disabled}, vlan: {id: 77, parent: end0}}
wireguard:
  - {name: wg0, addresses: [10.62.0.1/24], listen_port: 51820, peers: [{public_key: "AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8=", allowed_ips: [10.63.0.0/24]}]}
Y
)
check "the bond is up with its member" wait_for 15 c sh -c 'ip link show end1 | grep -q "master bond0" && ip addr show bond0 | grep -q 10.60.0.2/24'
check "the bridge is up with both members" wait_for 15 c sh -c 'ip link show end2 | grep -q "master br0" && ip link show lan77 | grep -q "master br0" && ip addr show br0 | grep -q 10.61.0.2/24'
check "the VLAN has its id" c sh -c 'ip -d link show lan77 | grep -q "id 77"'
check "the VLAN of the image is gone" c sh -c '! ip link show eth-vlan10'
check "the tunnel is up with its route" wait_for 15 c sh -c 'ip addr show wg0 | grep -q 10.62.0.1/24 && ip route | grep -q "10.63.0.0/24 dev wg0"'
check "the tunnel key is not world-readable" c sh -c 'test "$(stat -c "%a %G" /run/systemd/network/00-zion-wg0.netdev)" = "640 systemd-network"'
check "networkd reports no problem" applied
check "it can be confirmed" wait_for 10 confirm "$id"
sleep 5 # IPv6 addresses of the new links settle
before=$(events)
c network_ctrl apply-plan >/dev/null
check "applying again touches no link" no_event_since "$before"

echo "-- NAT"
id=$(set_config <<'Y' | change_id
interfaces: [{name: end0, type: ethernet, ipv4: {method: static, addresses: [10.50.0.7/24]}}]
wireguard: []
firewall: {masquerade: [end0], port_forwards: [{protocol: tcp, listen_port: 8090, interface: end0, destination: 10.50.0.1, destination_port: 9}]}
Y
)
check "bond, bridge and tunnel are gone" wait_for 15 c sh -c '! ip link show bond0 && ! ip link show br0 && ! ip link show wg0'
check "NAT rules are loaded" wait_for 10 c sh -c 'nft list table inet zion | grep -q masquerade && nft list table inet zion | grep -q "dnat ip to 10.50.0.1:9"'
check "forwarding is on" c sh -c 'test "$(cat /proc/sys/net/ipv4/ip_forward)" = 1 || test "$(cat /proc/sys/net/ipv4/conf/end0/forwarding)" = 1'
check "it can be confirmed" wait_for 10 confirm "$id"

echo "-- host settings (G13)"
c sh -c 'ssh-keygen -q -t ed25519 -N "" -f /tmp/key'
KEY=$(c cat /tmp/key.pub)
out=$(printf 'hostname: line-3\ntimezone: Asia/Kathmandu\nntp: {servers: [10.50.0.1]}\nssh: {enabled: true, authorized_keys: [{user: zion, keys: ["%s"]}]}\n' "$KEY" | set_config)
check "host settings need no confirmation" grep -q '"change_id": *""' <<<"$out"
check "the host name is set" wait_for 10 c sh -c 'test "$(hostname)" = line-3 && grep -qx line-3 /etc/hostname'
check "the time zone is set" wait_for 10 c sh -c 'readlink /etc/localtime | grep -q Asia/Kathmandu'
check "chrony has the server" wait_for 10 c sh -c 'chronyc -n sources | grep -q 10.50.0.1'
c sh -c 'mkdir -p /run/systemd/system/systemd-hostnamed.service.d; printf "[Service]\nExecStartPre=/bin/sleep 14\n" > /run/systemd/system/systemd-hostnamed.service.d/slow.conf; systemctl daemon-reload; systemctl stop systemd-hostnamed'
printf 'hostname: line-4\n' | set_config >/dev/null
check "a slow hostnamed is waited for" wait_for 45 c sh -c 'test "$(hostname)" = line-4'
check "and the settings count as applied" wait_for 20 applied
c sh -c 'rm -r /run/systemd/system/systemd-hostnamed.service.d; systemctl daemon-reload'
c cp /tmp/key /run/lan-key
check "SSH accepts the key" wait_for 10 lan ssh -i /run/lan-key -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o BatchMode=yes zion@10.50.0.7 true
printf 'ssh: {enabled: false, authorized_keys: []}\n' | set_config >/dev/null
check "SSH is off again" wait_for 10 filtered 10.50.0.7 22
check "the socket is closed" c sh -c '! systemctl is-active sshd.socket'

echo "-- Wi-Fi"
id=$(printf 'wifi: {country: DE, access_point: {enabled: true, interface: wl-ap, ssid: zion, psk: longenough}}\n' | set_config | change_id)
check "hostapd starts for an interface with a dash in its name" wait_for 10 c grep -q "^interface=wl-ap" /tmp/hostapd-started
check "polkit let networkd start it" applied
printf 'wifi: {country: DE, access_point: {enabled: false}}\n' | set_config >/dev/null
check "and stops when switched off" wait_for 10 c sh -c "! systemctl is-active 'hostapd@wl\\x2dap.service'"
c sh -c 'mkdir -p /tmp/w; sed -n "/=== .*wpa_supplicant-wlan0/,/^=== /p" /src/daemons/networkd/test/golden/wifi-nat.expected | grep -v "^===" > /tmp/w/wpa.conf; sed -n "/=== .*hostapd-wlan1/,/^=== /p" /src/daemons/networkd/test/golden/wifi-nat.expected | grep -v "^===" | sed "s/^driver=.*/driver=none/" > /tmp/w/hostapd.conf'
check "wpa_supplicant reads the file" c sh -c 'timeout 2 wpa_supplicant -D none -i wlan0 -c /tmp/w/wpa.conf > /tmp/w/wpa.log 2>&1; test -s /tmp/w/wpa.conf && ! grep -iE "line [0-9]+:|failed to (read|parse)" /tmp/w/wpa.log'
check "hostapd reads the file" c sh -c 'timeout 2 hostapd /tmp/w/hostapd.conf > /tmp/w/hostapd.log 2>&1; test -s /tmp/w/hostapd.conf && ! grep -iE "line [0-9]+:|errors? found" /tmp/w/hostapd.log'
check "neither daemon restarted by itself" c sh -c 'journalctl -u instr-networkd | grep -c "Main process exited" | grep -qx 1'

if [ "$fails" -gt 0 ]; then
    c network_ctrl status || true
    c journalctl --no-pager -n 80 -u instr-networkd -u instr-istate -u systemd-networkd || true
    c sh -c 'tail -n 5 /tmp/w/wpa.log /tmp/w/hostapd.log; networkctl; ip -br addr; nft list table inet zion' || true
    echo "$fails check(s) failed"
    exit 1
fi
echo "all checks passed"
