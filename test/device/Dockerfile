# Runs the shipped units, users, tmpfiles and polkit rules under a real
# systemd, with the binaries from the host-debug build. See run.sh.
FROM ubuntu:24.04
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
      systemd systemd-sysv dbus polkitd procps \
      libgrpc++1.51t64 libprotobuf32t64 libyaml-cpp0.8 libcurl4t64 openssl \
 && rm -rf /var/lib/apt/lists/* \
 && rm -f /etc/systemd/system/*.wants/* /lib/systemd/system/multi-user.target.wants/* \
          /lib/systemd/system/sockets.target.wants/*udev* /lib/systemd/system/sysinit.target.wants/*udev* \
 && systemctl mask systemd-resolved.service systemd-timesyncd.service systemd-networkd.service
STOPSIGNAL SIGRTMIN+3
CMD ["/src/test/device/init.sh"]
