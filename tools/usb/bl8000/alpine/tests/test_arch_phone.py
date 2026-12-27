#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Offline checks for the Arch helper. No real USB, IP or SSH commands."""
import base64
from dataclasses import replace
import importlib.util
import os
from pathlib import Path
import sys
import tempfile
from unittest.mock import patch

script = Path(__file__).resolve().parents[1] / "arch-phone.py"
spec = importlib.util.spec_from_file_location("arch_phone", script)
ap = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = ap
spec.loader.exec_module(ap)


def denied(f, *args):
    try:
        f(*args)
    except ap.Refused:
        return
    raise AssertionError("unexpected acceptance")


def fake_pair(sysfs, ident):
    usb = sysfs / "devices" / f"3-{ident}"
    bus = sysfs / "bus/usb"
    usb.mkdir(parents=True)
    (usb / "subsystem").symlink_to(bus)
    for name, value in (("idVendor", "1d6b"), ("idProduct", "0104"), ("serial", "BL8000LINUX"),
                        ("product", ap.PRODUCT), ("busnum", 3), ("devnum", 9 + ident)):
        (usb / name).write_text(str(value) + "\n")
    for index, kind, name, driver in ((2, "net", f"test{ident}", "cdc_ncm"),
                                      (0, "tty", f"ttyACM{ident}", "cdc_acm")):
        interface = usb / f"3-{ident}:1.{index}"
        interface.mkdir()
        (interface / "driver").symlink_to(bus / "drivers" / driver)
        node = sysfs / "class" / kind / name
        node.mkdir(parents=True)
        (node / "device").symlink_to(interface)
        if kind == "net":
            (node / "address").write_text(ap.MAC)
            (node / "ifindex").write_text(str(100 + ident))
        else:
            (node / "dev").write_text(f"166:{ident}")
    return usb


def address(name, idx, local, size):
    return {"ifname": name, "ifindex": idx, "flags": ["UP"],
            "addr_info": [{"family": "inet", "local": local, "prefixlen": size}]}


def modem_lines(samples):
    # The port opens later than one second, then drops carrier mid-handshake.
    now = [0]
    states = iter(samples)
    def ioctl(fd, cmd, pins, mutate):
        assert fd == 99 and cmd == ap.termios.TIOCMGET and mutate
        pins[0] = next(states, 0)
    def pause(duration):
        now[0] += duration
    with patch.object(ap.fcntl, "ioctl", side_effect=ioctl), \
            patch.object(ap.time, "monotonic", side_effect=lambda: now[0]), \
            patch.object(ap.time, "sleep", side_effect=pause):
        ap.wait_console(99, 3)
    return now[0]


dsr = ap.termios.TIOCM_DSR
both = dsr | ap.termios.TIOCM_CAR
assert modem_lines([0] * 25 + [both, both, dsr, both, both, both]) > 1.45
denied(modem_lines, [dsr] * 100)
denied(modem_lines, [both, 0] * 50)


with tempfile.TemporaryDirectory() as tmp:
    base = Path(tmp)
    sysfs = base / "sys"
    for module in ("cdc_ncm", "cdc_acm"):
        (sysfs / "bus/usb/drivers" / module).mkdir(parents=True)
    usb = fake_pair(sysfs, 1)
    link = ap.discover(sysfs)
    assert link.iface == "test1" and link.tty_name == "ttyACM1" and link.usb == usb
    assert link.tty_dev == os.makedev(166, 1)
    usb2 = fake_pair(sysfs, 2)
    denied(ap.discover, sysfs)
    (usb2 / "idProduct").write_text("9999")
    assert ap.discover(sysfs) == link
    (usb / "product").write_text("BL8000 Alpine 0.13.2")
    denied(ap.discover, sysfs)
    (usb / "product").write_text(ap.PRODUCT)
    (sysfs / "class/tty/ttyACM1/device").unlink()
    assert ap.discover(sysfs) is None  # do not pair a different device's tty
    good = address("test1", 101, ap.LOCAL, 30)
    assert ap.addresses([good], link) == (True, True)
    denied(ap.addresses, [good, address("wlan0", 4, "192.168.77.42", 24)], link)
    denied(ap.addresses, [address("test1", 102, ap.LOCAL, 30)], link)
    denied(ap.addresses, [address("test1", 101, ap.LOCAL, 24)], link)
    denied(ap.addresses, [good, address("test1", 101, "192.168.79.1", 30)], link)
    route = {"dev": "test1", "dst": ap.SERVER}
    with patch.object(ap, "check_link"), patch.object(ap.subprocess, "run") as command:
        for path in (dict(route, dev="eth0"), dict(route, gateway="10.0.0.1"), dict(route, via="eth0")):
            with patch.object(ap, "ip_json", side_effect=[[good], [good], [path]]):
                denied(ap.setup_address, link, False)
        with patch.object(ap, "ip_json", side_effect=[[good], [good], [route]]):
            ap.setup_address(link, True)
        command.assert_not_called()

    blob = base64.b64encode(ap.PUB_PREFIX + bytes(range(32)))
    prefix = ap.FRAME + b"ssh-ed25519 "
    msg = prefix + blob
    assert ap.decode_line(msg) == blob
    for bad in (msg + b"\n", b" " + msg, msg + b" comment", msg[:-1], b"unexpected",
                ap.FRAME + b"unpaired", ap.FRAME + b"not-ready",
                prefix + base64.b64encode(ap.PUB_PREFIX + bytes(32)), prefix + b"A" * 68):
        denied(ap.decode_line, bad)
    record = ap.key_record(blob)
    known = base / "known_hosts"
    known.write_bytes(record)
    known.chmod(0o600)
    assert ap.cached_record(known) == blob
    known.write_bytes(record * 2)
    denied(ap.cached_record, known)
    known.write_bytes(record)
    known.chmod(0o644)
    denied(ap.cached_record, known)
    fake = base / "wrong"
    fake.symlink_to(known)
    denied(ap.cached_record, fake)
    for program in ("ssh", "sftp"):
        opts = ap.openssh(program, Path("/demo/key"), known)
        assert opts[0] == "/usr/bin/" + program and opts[-1] == "lab@192.168.77.2"
        for option in ("StrictHostKeyChecking=yes", "IdentitiesOnly=yes", "PasswordAuthentication=no",
                       "ForwardAgent=no", "BindAddress=192.168.77.1", "UpdateHostKeys=no",
                       "UserKnownHostsFile=" + str(known), "GlobalKnownHostsFile=" + str(known)):
            assert option in opts
    with patch.dict(os.environ, {"XDG_RUNTIME_DIR": tmp}), patch.object(ap, "check_link"), \
            patch.object(ap, "read_acm", return_value=blob) as read:
        assert ap.trust(link, 1) == ap.trust(link, 1) == blob and read.call_count == 1
        assert ap.trust(replace(link, dev=55), 1) == blob and read.call_count == 2
        assert ap.trust(replace(link, ifindex=55), 1) == blob and read.call_count == 3
    print("Arch NCM/ACM selection, key records, route refusal and strict OpenSSH arguments checked.")
