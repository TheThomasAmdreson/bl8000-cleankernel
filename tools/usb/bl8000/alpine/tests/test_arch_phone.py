#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Offline checks for the Arch helper. No real USB, IP or SSH commands."""
import base64
from contextlib import redirect_stdout
import io
from dataclasses import replace
import importlib.util
import os
from pathlib import Path
import select
import signal
import termios
import threading
from types import SimpleNamespace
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
    base = Path(tmp).resolve()
    sysfs = base / "sys"
    for module in ("cdc_ncm", "cdc_acm"):
        (sysfs / "bus/usb/drivers" / module).mkdir(parents=True)
    usb = fake_pair(sysfs, 1)
    link = ap.discover(sysfs)
    assert link.iface == "test1" and link.tty_name == "ttyACM1" and link.usb == usb
    assert link.tty_dev == os.makedev(166, 1)
    port = ap.discover_console(sysfs)
    assert port.tty_name == link.tty_name and port.tty_dev == link.tty_dev
    assert port.usb == link.usb
    (usb / "idVendor").write_text("0525")
    (usb / "idProduct").write_text("a4a7")
    assert ap.discover_console(sysfs) == port and ap.discover(sysfs) is None
    (usb / "serial").write_text("OTHER")
    assert ap.discover_console(sysfs) is None
    (usb / "serial").write_text("BL8000LINUX")
    (usb / "idVendor").write_text("1d6b")
    (usb / "idProduct").write_text("0104")
    usb2 = fake_pair(sysfs, 2)
    denied(ap.discover, sysfs)
    denied(ap.discover_console, sysfs)
    (usb2 / "idProduct").write_text("9999")
    assert ap.discover(sysfs) == link
    (usb / "product").write_text("BL8000 Alpine 0.13.8")
    denied(ap.discover, sysfs)
    assert ap.discover_console(sysfs) is None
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

# Only private PTYs. Do not discover, open or send data to host USB devices.
def original(fd):
    attrs = termios.tcgetattr(fd)
    attrs[3] |= termios.ECHO | termios.ECHONL | termios.ICANON
    attrs[0] |= termios.ICRNL | termios.IXON
    attrs[1] |= termios.OPOST
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
    return termios.tcgetattr(fd)


def get_exact(fd, expect):
    chunks = bytearray()
    while len(chunks) < len(expect):
        assert select.select([fd], [], [], 3)[0], (len(chunks), len(expect))
        chunk = os.read(fd, len(expect)-len(chunks))
        assert chunk
        chunks.extend(chunk)
    assert bytes(chunks) == expect


def two_terminals(action):
    serial, peer = os.openpty()
    source, keyboard = os.openpty()
    port = ap.ConsolePort(os.ttyname(peer), Path("/fixture"), 3, 5, os.fstat(peer).st_rdev)
    tty_saved = original(keyboard)
    device_saved = original(peer)
    started = threading.Event()
    failures = []
    handlers = {n: signal.getsignal(n) for n in
                (signal.SIGTERM, signal.SIGHUP, signal.SIGQUIT, signal.SIGINT, signal.SIGTSTP)}

    def exercise():
        try:
            assert started.wait(4)
            ap.verify_raw(keyboard)
            ap.verify_raw(peer)
            # Output or terminal status requests must never echo back.
            message = b"~ # \x1b[6n\r\n" + b"AB" * 680
            os.write(serial,message)
            get_exact(source, message)
            assert not select.select([serial], [], [], 0.05)[0]
            # The app on the phone controls visible and hidden prompts.
            sample = b"sample\r\x03\x04\x11\x13\n" + "проверка".encode()
            os.write(source, sample)
            get_exact(serial, sample)
            assert not select.select([source], [], [], 0.05)[0]
            if action == "drift":
                original(peer)
                os.write(source,b"must not send\n")
            else:
                # Neither the escape byte nor the rest of a paste may leak.
                os.write(source,b"\x1dafter escape\n")
        except BaseException as exc:
            failures.append(exc)
            os.write(source,b"\x1d")

    real_pump = ap.pump_console

    def active(link, fd, keyboard, display):
        if action == "interrupt":
            signal.getsignal(signal.SIGTERM)(signal.SIGTERM, None)
        if action == "unplug":
            raise OSError("synthetic disconnect")
        started.set()
        return real_pump(link,fd,keyboard,display)

    try:
        with patch.object(ap, "check_link", return_value=None), \
                patch.object(ap, "wait_console", return_value=None), \
                patch.object(ap, "pump_console", side_effect=active), \
                patch.object(ap.os, "tcgetpgrp", return_value=os.getpgrp()), \
                patch.object(ap.subprocess,"run",return_value=SimpleNamespace(returncode=1)), \
                redirect_stdout(io.StringIO()):
            denied(ap.console, port, 2, keyboard, peer)
            denied(ap.console, port, 2, peer, peer)
            if action == "interrupt":
                try:
                    ap.console(port, 2, keyboard, keyboard)
                except SystemExit as exc:
                    assert exc.code == 128 + signal.SIGTERM
                else:
                    raise AssertionError("missed signal")
            elif action == "unplug":
                try:
                    ap.console(port, 2, keyboard, keyboard)
                except OSError as exc:
                    assert "synthetic disconnect" in str(exc)
                else:
                    raise AssertionError("missed disconnect")
            else:
                job = threading.Thread(target=exercise, daemon=True)
                job.start()
                if action == "drift":
                    denied(ap.console, port, 2, keyboard, keyboard)
                else:
                    assert ap.console(port, 2, keyboard, keyboard) == 0
                job.join(timeout=4)
                assert not job.is_alive() and not failures, failures
        assert all(signal.getsignal(n)==handler for n,handler in handlers.items())
        # Darwin presents PENDIN until an empty select following the
        # raw-to-canonical transition. Keep the full termios comparison.
        assert not select.select([keyboard, peer], [], [], 0)[0]
        assert termios.tcgetattr(keyboard) == tty_saved
        assert termios.tcgetattr(peer) == device_saved
        assert not select.select([serial], [], [], 0.04)[0]
        reopened = os.open(port.tty_name, os.O_RDWR | os.O_NONBLOCK | os.O_NOCTTY)
        os.close(reopened)
    finally:
        for fd in (keyboard,source,peer,serial):
            os.close(fd)


def public_exchange():
    serial, peer = os.openpty()
    port = ap.ConsolePort(os.ttyname(peer), Path("/fixture"), 3, 5, os.fstat(peer).st_rdev)
    saved = original(peer)
    failures = []

    def answer():
        try:
            get_exact(serial,b"\x05")
            assert not select.select([serial], [], [], 0.05)[0]
            os.write(serial,msg+b"\r\n")
        except BaseException as exc:
            failures.append(exc)
    try:
        with patch.object(ap, "check_link", return_value=None), \
                patch.object(ap, "wait_console", return_value=None), \
                patch.object(ap.subprocess,"run",return_value=SimpleNamespace(returncode=1)):
            denied(ap.read_acm, replace(port,tty_dev=0), 1)
            job = threading.Thread(target=answer, daemon=True)
            job.start()
            assert ap.read_acm(port, 3) == blob
            job.join(timeout=4)
            assert not job.is_alive() and not failures, failures
            assert not select.select([peer], [], [], 0)[0]
            assert termios.tcgetattr(peer)==saved
            assert not select.select([serial], [], [], 0.04)[0]
    finally:
        os.close(serial)
        os.close(peer)


with patch.object(sys, "platform", "linux"), patch.object(ap.os, "getuid", return_value=901), \
        patch.object(ap.os, "geteuid", return_value=901), patch.object(ap, "wait_link", return_value=port), \
        patch.object(ap, "trust") as record, patch.object(ap, "setup_address") as address_setup, \
        patch.object(ap, "console", return_value=0) as terminal, redirect_stdout(io.StringIO()):
    with patch.object(sys,"argv",["arch-phone.py","console"]):
        assert ap.main()==0
    terminal.assert_called_once_with(port,95)
    with patch.object(sys,"argv",["arch-phone.py","--up","console"]):
        denied(ap.main)
    record.assert_not_called()
    address_setup.assert_not_called()

signal.alarm(30)
try:
    public_exchange()
    for category in ("normal","interrupt","unplug","drift"):
        two_terminals(category)
finally:
    signal.alarm(0)
print("ACM terminal: console-only discovery, ENQ, raw I/O, escape, signal, disconnect and drift checks passed.")
