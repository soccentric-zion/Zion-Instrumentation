#!/bin/sh
# Container entry point: a cable with a LAN on the other end, the network files
# of the Zion image, stand-ins for the units meta-zion ships, then the same
# start as test/device.
set -eu
T=/src/daemons/networkd/test/image-network
mkdir -p /etc/systemd/network && cp "$T"/*.network "$T"/*.netdev /etc/systemd/network/

# Docker mounts these from outside; hostnamed replaces /etc/hostname as a file.
umount /etc/hostname /etc/hosts
echo zion > /etc/hostname

ip netns add lan
for n in 0 1 2; do
    ip link add "end$n" type veth peer name "lan$n"
    ip link set "lan$n" netns lan
    ip -n lan link set "lan$n" up
done
ip -n lan link set lo up
ip -n lan addr add 10.50.0.1/24 dev lan0
ip -n lan link add link lan0 name lan0.10 type vlan id 10
ip -n lan link set lan0.10 up
ip -n lan addr add 10.51.0.1/24 dev lan0.10

cat > /etc/systemd/system/lan-dhcp.service <<'U'
[Service]
NetworkNamespacePath=/run/netns/lan
ExecStart=/usr/sbin/dnsmasq -k --port=0 --log-dhcp --dhcp-authoritative --dhcp-leasefile=/tmp/leases --dhcp-range=10.50.0.100,10.50.0.150,1h --dhcp-range=10.51.0.100,10.51.0.150,1h
U
# Ubuntu's name for it is an alias of a masked unit.
rm -f /etc/systemd/system/chronyd.service /usr/lib/systemd/system/chrony.service /etc/systemd/system/chrony.service
# -x: never touch the clock, it is the one of the host.
cat > /etc/systemd/system/chronyd.service <<'U'
[Service]
ExecStartPre=+/bin/mkdir -p -m 0750 /run/chrony
ExecStart=/usr/sbin/chronyd -n -x -f /etc/chrony-test.conf
ExecReload=/usr/bin/chronyc reload sources
U
printf 'sourcedir /run/zion-net/chrony\nuser root\n' > /etc/chrony-test.conf
# There is no radio: this shows which instance starts, and which file it finds.
cat > /etc/systemd/system/hostapd@.service <<'U'
[Unit]
ConditionPathExists=/run/zion-net/hostapd-%I.conf
[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/bin/cp /run/zion-net/hostapd-%I.conf /tmp/hostapd-started
U
cat > /etc/systemd/system/sshd.socket <<'U'
[Socket]
ListenStream=22
Accept=yes
U
cat > /etc/systemd/system/sshd@.service <<'U'
[Service]
ExecStart=-/usr/sbin/sshd -i -f /etc/ssh/zion_test_config
StandardInput=socket
U
cat > /usr/libexec/zion-authorized-keys <<'U'
#!/bin/sh
exec cat "/run/zion-net/authorized_keys/$1"
U
chmod 755 /usr/libexec/zion-authorized-keys
mkdir -p /etc/ssh /run/sshd
ssh-keygen -q -t ed25519 -N '' -f /etc/ssh/ssh_host_ed25519_key
cat > /etc/ssh/zion_test_config <<'U'
PasswordAuthentication no
AuthorizedKeysCommand /usr/libexec/zion-authorized-keys %u
AuthorizedKeysCommandUser instr-networkd
U
useradd -m -s /bin/sh zion
usermod -p '*' zion

mkdir -p /etc/systemd/system/multi-user.target.wants
ln -sf /lib/systemd/system/systemd-networkd.service /etc/systemd/system/multi-user.target.wants/
ln -sf /etc/systemd/system/lan-dhcp.service /etc/systemd/system/multi-user.target.wants/
ln -sf /etc/systemd/system/chronyd.service /etc/systemd/system/multi-user.target.wants/
exec /src/test/device/init.sh
