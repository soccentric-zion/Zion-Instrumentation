#!/usr/bin/env python3
"""What the real zion-ota-agent needs around it on a build host.

    fake_device.py root DIR [--slot a|b] [--state confirmed|trial] [--version V] [--key FILE]
    fake_device.py package OUT VERSION KEY [--unsigned] [--size BYTES]
    fake_device.py swupdate DIR CTRL PROGRESS      plays the swupdate daemon
    fake_device.py -s CTRL -g PROGRESS PACKAGE     plays swupdate-client
"""
import argparse
import os
import shutil
import socket
import struct
import subprocess
import sys
import threading
import time
import uuid
from pathlib import Path


def put(root, rel, text=""):
    p = root / rel
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(text)


def make_root(a):
    root = Path(a.dir)
    for label, dev, mib in (("boot", "sda1", 512), ("rootfs-a", "sda2", 2048), ("rootfs-b", "sda3", 2048), ("pst", "sda4", 2048), ("home", "sda5", 8192)):
        put(root, f"dev/{dev}")
        put(root, f"sys/class/block/{dev}/size", f"{mib * 2048}\n")
        link = root / "dev/disk/by-partlabel" / label
        link.parent.mkdir(parents=True, exist_ok=True)
        link.unlink(missing_ok=True)
        link.symlink_to(f"../../{dev}")
    run = "sda2" if a.slot == "a" else "sda3"
    put(root, "proc/self/mountinfo", f"1 0 8:2 / / rw - ext4 /dev/{run} rw\n2 1 8:1 / /boot rw - vfat /dev/sda1 rw\n3 1 8:4 / /pst rw - ext4 /dev/sda4 rw\n4 1 8:5 / /home rw - ext4 /dev/sda5 rw\n")
    put(root, "etc/hostname", "zion-test\n")
    put(root, "etc/os-release", f'PRETTY_NAME="Zion OS {a.version}"\nVERSION_ID="{a.version}"\n')
    put(root, "etc/machine-id", "0123456789abcdef0123456789abcdef\n")
    put(root, "etc/swupdate/swupdate.cfg", 'identify: { name = "zion"; hardware-revision = "1.0"; };\n')
    put(root, "proc/device-tree/model", "Xilinx Kria KR260 Robotics Starter Kit\0")
    put(root, "proc/uptime", "42.00 90.00\n")
    put(root, "boot/Image", "OLDKERNEL")
    put(root, "boot/system.dtb", "OLDDTB")
    for d in ("home", "pst"):
        (root / d).mkdir(exist_ok=True)
    # a new boot: fresh boot id, empty /run
    put(root, "proc/sys/kernel/random/boot_id", f"{uuid.uuid4()}\n")
    shutil.rmtree(root / "run", ignore_errors=True)
    for m in ("slot_b", "upgrade_pending", "boot_state", "boot_ok"):
        (root / "boot" / m).unlink(missing_ok=True)
    if a.slot == "b":
        put(root, "boot/slot_b")
    if a.state == "trial":
        put(root, "boot/upgrade_pending")
        put(root, "boot/boot_state", f"slot={a.slot}\ntries_remaining=2\nconfirmed=false\n")
    if a.key:
        subprocess.run(["openssl", "genrsa", "-out", a.key, "2048"], check=True, capture_output=True)
        subprocess.run(["openssl", "rsa", "-in", a.key, "-pubout", "-out", str(root / "etc/swupdate/swupdate-public.pem")], check=True, capture_output=True)


def cpio(entries):
    out = b""
    for i, (name, data) in enumerate(entries + [("TRAILER!!!", b"")], 1):
        nm = name.encode() + b"\0"
        out += ("070701" + "".join("%08x" % v for v in (i, 0o100644, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(nm), 0))).encode() + nm
        out += b"\0" * (-len(out) % 4)
        out += data
        out += b"\0" * (-len(out) % 4)
    return out


def make_package(a):
    desc = f'software = {{ version = "{a.version}"; hardware-compatibility = ["1.0"]; images: ( ); }};'.encode()
    entries = [("sw-description", desc)]
    if not a.unsigned:
        sig = subprocess.run(["openssl", "dgst", "-sha256", "-sign", a.key], input=desc, check=True, capture_output=True).stdout
        entries.append(("sw-description.sig", sig))
    entries += [("rootfs.ext4.gz", os.urandom(a.size)), ("Image", os.urandom(500))]
    Path(a.out).write_bytes(cpio(entries))


def listen(path):
    s = socket.socket(socket.AF_UNIX)
    s.bind(path)
    s.listen(4)
    return s


def swupdate(a):
    watchers = []

    def accept_watchers(s):
        while True:
            c, _ = s.accept()
            c.sendall(struct.pack("<I4s", 0x20000, b"ACK\0"))
            watchers.append(c)

    def send(status, step=0, pct=0, hnd=b"", img=b""):
        msg = struct.pack("<IIIQIII256s64sII2048s", 0x20000, status, 0, 0, 4, step, pct, img, hnd, 1, 0, b"")
        for c in watchers:
            try:
                c.sendall(msg)
            except OSError:
                pass

    threading.Thread(target=accept_watchers, args=(listen(a.progress),), daemon=True).start()
    ctrl = listen(a.ctrl)
    boot = Path(a.dir) / "boot"
    while True:
        c, _ = ctrl.accept()
        c.makefile().readline()
        target = "a" if (boot / "slot_b").exists() else "b"
        send(1)
        send(2, 1, 0, b"shellscript", b"pre-install.sh")
        for pct in (0, 50, 100):
            send(2, 2, pct, b"raw", b"rootfs.ext4.gz")
            time.sleep(0.1)
        send(2, 3, 100, b"rawfile", b"Image")
        send(2, 4, 0, b"shellscript", b"post-install.sh")
        (boot / "slot_b").unlink(missing_ok=True)
        if target == "b":
            (boot / "slot_b").touch()
        (boot / "upgrade_pending").touch()
        (boot / "boot_state").write_text(f"slot={target}\ntries_remaining=3\nconfirmed=false\n")
        send(3)
        c.sendall(b"OK\n")
        c.close()


def client(args):
    s = socket.socket(socket.AF_UNIX)
    s.connect(args[args.index("-s") + 1])
    s.sendall((args[-1] + "\n").encode())
    return 0 if s.makefile().readline().strip() == "OK" else 1


def main():
    if "-s" in sys.argv[1:]:
        return client(sys.argv[1:])
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(required=True)
    r = sub.add_parser("root")
    r.add_argument("dir")
    r.add_argument("--slot", choices="ab", default="a")
    r.add_argument("--state", choices=["confirmed", "trial"], default="confirmed")
    r.add_argument("--version", default="1.0.0")
    r.add_argument("--key")
    r.set_defaults(run=make_root)
    p = sub.add_parser("package")
    p.add_argument("out")
    p.add_argument("version")
    p.add_argument("key")
    p.add_argument("--unsigned", action="store_true")
    p.add_argument("--size", type=int, default=3000)
    p.set_defaults(run=make_package)
    s = sub.add_parser("swupdate")
    s.add_argument("dir")
    s.add_argument("ctrl")
    s.add_argument("progress")
    s.set_defaults(run=swupdate)
    a = ap.parse_args()
    a.run(a)
    return 0


if __name__ == "__main__":
    sys.exit(main())
