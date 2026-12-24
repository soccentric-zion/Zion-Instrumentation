# instr-networkd against the real services: systemd-networkd, nftables, polkit,
# hostnamed, timedated, chrony and sshd, with a DHCP server on the other end of
# the cable. See run.sh.
FROM ubuntu:24.04
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
      systemd systemd-sysv dbus polkitd procps iproute2 iputils-ping netcat-openbsd tzdata \
      nftables wpasupplicant hostapd chrony dnsmasq-base openssh-server openssh-client \
      libgrpc++1.51t64 libprotobuf32t64 libyaml-cpp0.8 libcurl4t64 openssl \
 && rm -rf /var/lib/apt/lists/* \
 && rm -f /etc/systemd/system/*.wants/* /lib/systemd/system/multi-user.target.wants/* \
          /lib/systemd/system/sockets.target.wants/*udev* /lib/systemd/system/sysinit.target.wants/*udev* \
 && systemctl mask systemd-resolved.service systemd-timesyncd.service chrony.service ssh.service ssh.socket \
 && rm -f /etc/ssh/ssh_host_*
STOPSIGNAL SIGRTMIN+3
CMD ["/src/test/network/init.sh"]
