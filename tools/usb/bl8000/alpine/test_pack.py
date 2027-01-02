# SPDX-License-Identifier: GPL-2.0-only
"""Run with python3 -B test_pack.py. Set BL8000_BASE and BL8000_APKS for
the optional offline archive checks. No target code is executed.
"""

import base64
import csv
from dataclasses import replace
import gzip
import hashlib
import os
from pathlib import Path
import stat
import struct
import tempfile
import unittest
from unittest import mock
import zipfile
import zlib

import check_image
import pack


def example_elf(extra=None):
    """Minimal ELF fixture for the host parser, never an installable phone."""
    ident = b"\x7fELF\x02\x01\x01" + bytes(9)
    count = 2 if extra else 1
    addr = 0x400000
    size = 64 + count * 56 + 16
    ehdr = struct.pack("<16sHHIQQQIHHHHHH", ident, 2, 183, 1, addr + size - 16,
                       64, 0, 0, 64, 56, count, 0, 0, 0)
    load = struct.pack("<II6Q", 1, 5, 0, addr, 0, size, size, 4096)
    segment = struct.pack("<II6Q", extra, 4, size - 16, 0, 0, 16, 16, 8) if extra else b""
    return ehdr + load + segment + struct.pack("<QQ", 1, 0)


KEY = b"ssh-ed25519 " + base64.b64encode(b"\0\0\0\x0bssh-ed25519\0\0\0\x20" + bytes(range(32)))


class Checks(unittest.TestCase):
    def test_eea(self):
        model = pack.eea_profile
        self.assertEqual(model.verify(None, None), b"")
        label = model.MARK
        old = bytes(64) + check_image.CMDLINE
        cmd = old + b" bl8000.usb2_only=1" + label
        flag = b" bl8000.kms=native"
        check_image.check_cmdline((cmd + flag).ljust(2048, b"\0"), False, True, label, True)
        for invalid in (cmd, cmd + flag * 2, cmd + flag + b"1", cmd + b" bl8000.kms=lk"):
            with self.assertRaisesRegex(ValueError, "LK parameters"):
                check_image.check_cmdline(invalid.ljust(2048, b"\0"), False, True, label, True)
        marked = (old + label).ljust(2048, b"\0")
        check_image.check_cmdline(marked, False, False, label)
        with self.assertRaises(ValueError):
            check_image.check_cmdline(marked, False)
        with self.assertRaises(ValueError):
            check_image.check_cmdline(old.ljust(2048, b"\0"), False, False, label)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            props = {k: k.encode() for k in model.A_FILES}
            def expected(b):
                return len(b), hashlib.sha256(b).hexdigest()
            vendor = root / "vendor.img"
            vendor.write_bytes(b"sample-vendor")
            archive = root / "test.zip"
            files = {name: expected(b) for name, b in props.items()}
            for name, data in props.items():
                (root / name).write_bytes(data)
            n, sha = expected(vendor.read_bytes())
            with mock.patch.multiple(model, EEA_BYTES=n, EEA_SHA=sha, A_FILES=files):
                self.assertEqual(model.verify(root, vendor), label)
                with zipfile.ZipFile(archive, "w") as z:
                    for name, data in props.items():
                        z.writestr("firmware/" + name, data)
                self.assertEqual(model.verify(archive, vendor), label)
                with zipfile.ZipFile(archive, "a") as z:
                    z.writestr("lk_a.img", props["lk_a.img"])
                with self.assertRaises(ValueError):
                    model.verify(archive, vendor)
                for name, data in props.items():
                    (root / name).write_bytes(bytes(len(data)))
                    with self.assertRaises(ValueError):
                        model.verify(root, vendor)
                    (root / name).write_bytes(data)
                vendor.write_bytes(bytes(n))
                with self.assertRaises(ValueError):
                    model.verify(root, vendor)
                with self.assertRaises(ValueError):
                    model.verify(root, None)

    def test_display_profile(self):
        config = "".join(f"CONFIG_{n}=y\n" for n in (*check_image.REQUIRED, *check_image.SPI_TOUCH)).encode()
        config += b"CONFIG_MTK_MD1_SUPPORT=25\n"
        config += f'CONFIG_LOCALVERSION="-bl8000-{check_image.RELEASE}"\n'.encode()
        check_image.check_profile(config)
        for invalid in (b"", b"CONFIG_MTK_MD1_SUPPORT=14\n",
                        b"CONFIG_MTK_MD1_SUPPORT=25\nCONFIG_MTK_MD1_SUPPORT=25\n"):
            with self.assertRaisesRegex(ValueError, "MD1"):
                check_image.check_profile(config.replace(b"CONFIG_MTK_MD1_SUPPORT=25\n", invalid))
        stem = f'-bl8000-{check_image.RELEASE}'.encode()
        lab = config.replace(stem + b'"', stem + b'-lab"')
        lab += ''.join(f'CONFIG_{n}=y\n' for n in check_image.POWER_LAB).encode()
        check_image.check_profile(lab, power_lab=True)
        for n in check_image.POWER_LAB:
            for mixed in (lab.replace(f'CONFIG_{n}=y'.encode(), b''),
                          lab.replace(f'CONFIG_{n}=y'.encode(), f'CONFIG_{n}=m'.encode()),
                          lab + f'CONFIG_{n}=y\n'.encode()):
                with self.assertRaisesRegex(ValueError, n):
                    check_image.check_profile(mixed, power_lab=True)
            with self.assertRaisesRegex(ValueError, n):
                check_image.check_profile(config + f'CONFIG_{n}=y\n'.encode())
        with self.assertRaises(ValueError):
            check_image.check_profile(lab)
        with self.assertRaises(ValueError):
            check_image.check_profile(lab, True, True)
        with self.assertRaises(ValueError):
            check_image.check_profile(lab + b'CONFIG_USB_STORAGE=y\n', power_lab=True)
        with self.assertRaisesRegex(ValueError, "built-in Ilitek"):
            check_image.check_profile(config + b'CONFIG_EXTRA_FIRMWARE="bl8000-ili.bin"\n')
        with self.assertRaisesRegex(ValueError, "built-in Mali"):
            check_image.check_profile(config + b'CONFIG_EXTRA_FIRMWARE="valhall-1691526.wa"\n')
        for n in ("DEBUG_FS", "MALI_MIDGARD", "MALI_CSF_SUPPORT", "NL80211_TESTMODE", "BT"):
            with self.assertRaisesRegex(ValueError, n):
                check_image.check_profile(config + f"CONFIG_{n}=y\n".encode())
        with self.assertRaisesRegex(ValueError, "payload path"):
            check_image.check_touch_node({"lib/firmware/updates/bl8000-ili.bin": None}, False)
        for n in ("BL8000_DSI_BLANK", "DRM_BL8000_LK", "VT_CONSOLE", "FB_BL8000_LK",
                  "FRAMEBUFFER_CONSOLE", "BACKLIGHT_BL8000", "FONT_SUN12x22",
                  "USB_CONFIGFS_ACM", "USB_CONFIGFS_NCM", "MEDIATEK_WATCHDOG",
                  "MTK_PMQOS", "MT6877_HELIO_DVFSRC", "MEDIATEK_DRAMC", "CPU_IDLE",
                  "MTK_LPM_MT6877", "MTK_LVTS_MT6877", "MT6360_PMU_CHARGER_TYPE_DETECT",
                  "BL8000_SC8541_STATUS", *check_image.SPI_TOUCH, "CRC32", "BL8000_POWER",
                  "BL8000_GAUGE_SOC", "TCPC_MT6360", "USB_MTU3_DUAL_ROLE", "EXTCON_MTK_USB",
                  "MT6359P_BL8000_BATTERY", "BL8000_NANOHUB"):
            with self.subTest(required=n), self.assertRaisesRegex(ValueError, n):
                check_image.check_profile(config.replace(f"CONFIG_{n}=y".encode(), b""))
        for n in ("DRM_MEDIATEK", "DRM_FBDEV_EMULATION", "FRAMEBUFFER_CONSOLE_DEFERRED_TAKEOVER",
                  "BLK_DEV_SD", "DEVTMPFS", "BLK_DEV_BSG", "BLK_DEV_BSGLIB", "CHR_DEV_SG",
                  "USB_XHCI_HCD", "TOUCHSCREEN_BL8000_ILI", "SPI_SPIDEV"):
            with self.subTest(excluded=n), self.assertRaisesRegex(ValueError, n):
                check_image.check_profile(config + f"CONFIG_{n}=y\n".encode())

    def test_arm64_gzip(self):
        image = bytes(56) + b"ARM\x64" + bytes(4)
        zipped = pack.kernel_gzip(image)
        self.assertEqual(zipped[:3], b"\x1f\x8b\x08")
        self.assertEqual(gzip.decompress(zipped), image)
        self.assertEqual(pack.kernel_gzip(zipped), zipped)
        with self.assertRaisesRegex(ValueError, "double gzip"):
            pack.kernel_gzip(gzip.compress(zipped))
        for bad in (b"not an Image", bytes(64), gzip.compress(bytes(64)),
                    zipped + zipped, zipped[:-1], zipped[:-1] + b"\xff"):
            with self.assertRaises((ValueError, zlib.error)):
                pack.kernel_gzip(bad)

    def test_elf(self):
        elf = example_elf()
        pack.check_phone(elf)
        for bad in (b"", elf[:-1], elf[:18] + b"\x3e\0" + elf[20:],
                    example_elf(2), example_elf(3), elf[:24] + bytes(8) + elf[32:]):
            with self.assertRaises(ValueError):
                pack.check_phone(bad)

    def test_public_key(self):
        self.assertEqual(pack.public_key(KEY + b" lab@host\r\n"), KEY + b"\n")
        for bad in (b"", b"restrict " + KEY, b"ssh-ed25519 AAAA", KEY + b"\n" + KEY,
                    KEY + b"\n\n", KEY + b"\0", b"-----BEGIN OPENSSH PRIVATE KEY-----",
                    KEY.replace(b"ssh-ed25519", b"ssh-rsa")):
            with self.assertRaises(ValueError):
                pack.public_key(bad)

    def test_handoff_key(self):
        name = "etc/bl8000/authorized_keys"
        pub = pack.Node(1, 0o100644, data=KEY + b"\n")
        other = b"ssh-ed25519 " + base64.b64encode(
            b"\0\0\0\x0bssh-ed25519\0\0\0\x20" + bytes(reversed(range(32))))
        self.assertEqual(check_image.verify_enrollment({}, b""), "enroll via ACM")
        self.assertEqual(check_image.verify_enrollment({name: pub}, KEY + b" pc"), "one public key")
        for nodes, key in (({}, KEY), ({name: pub}, b""), ({name: pub}, other),
                           ({name: replace(pub, mode=0o100666)}, KEY),
                           ({name: replace(pub, uid=2200)}, KEY)):
            with self.assertRaises(ValueError):
                check_image.verify_enrollment(nodes, key)

    def test_newc(self):
        root = pack.Node(1, stat.S_IFDIR | 0o755, links=2)
        link = pack.Node(2, stat.S_IFLNK | 0o777, data=b"/bin/busybox")
        file = pack.Node(3, stat.S_IFREG | 0o600, data=b"12345")
        nodes = {".": root, "sh": link, "f": file}
        raw = pack.write_newc(nodes)
        self.assertEqual(pack.parse_newc(raw), nodes)
        for bad in (raw[:110], raw + b"other", pack.write_newc({".": root, "../bad": file}),
                    pack.write_newc({".": root, "a": link, "a/b": file}),
                    pack.write_newc({".": root, "a": file, "b": file}),
                    pack.write_newc({".": root, "f": pack.Node(2, file.mode, links=2)})):
            with self.assertRaises(ValueError):
                pack.parse_newc(bad)

    def test_pin_and_output(self):
        with self.assertRaisesRegex(ValueError, "SHA-256"):
            pack.assemble(b"wrong base", b"", b"", Path("."))
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name in pack.APKS:
                (root / name).write_bytes(b"bad")
            with self.assertRaisesRegex(ValueError, "SHA-256"):
                list(pack.ssh_programs(root))
            out = root / "boot.img"
            pack.publish(out, b"original")
            with self.assertRaises(FileExistsError):
                pack.publish(out, b"changed")
            self.assertEqual(out.read_bytes(), b"original")


@unittest.skipUnless(os.getenv("BL8000_BASE") and os.getenv("BL8000_APKS"),
                     "provide BL8000_BASE and BL8000_APKS for offline integration")
class PinnedArchive(unittest.TestCase):
    @unittest.skipUnless(os.getenv("BL8000_VENDOR_IMG") or os.getenv("BL8000_FACTORY_IMAGE"),
                         "requires original local BL8000 materials")
    def test_selected_station_and_gpu_inputs(self):
        base = Path(os.environ["BL8000_BASE"])
        apks = Path(os.environ["BL8000_APKS"])
        vendor = os.environ.get("BL8000_VENDOR_IMG") or None
        factory = os.environ.get("BL8000_FACTORY_IMAGE") or None
        if vendor:
            vendor = Path(vendor).resolve(strict=True)
        if factory:
            factory = Path(factory).resolve(strict=True)
        fixture = bytes(56) + b"ARM\x64" + bytes(4)
        boot = pack.assemble(base, fixture, example_elf(), apks, vendor_img=vendor,
                             factory_image=factory)
        nodes = pack.parse_newc(pack.gunzip(pack.split_boot(boot)[2]))
        pack.station_packages.verify(nodes, bool(vendor))
        pack.stock_material.verify(nodes, vendor)
        pack.gpu_material.verify(nodes, factory)
        if vendor:
            # Independent inventory from both original filesystem images.
            # Include the four exact partitions consumed by CONNINFRA,
            # not just the hash of the output archive as a whole.
            maps = {755126272: "firmware-map.tsv", 755245056: "firmware-map-eea.tsv"}
            doc = Path(__file__).resolve().parents[4] / "Documentation/bl8000/wifi"
            count = 0
            files = set()
            with (doc / maps[vendor.stat().st_size]).open(encoding="ascii") as src:
                for row in csv.DictReader(src, delimiter="\t"):
                    name = row["filename"]
                    if row["purpose"] == "reference-only":
                        self.assertNotIn(pack.stock_material.DIRECTORY + "/" + name, nodes)
                        continue
                    data = nodes[pack.stock_material.DIRECTORY + "/" + name].data
                    start, size = int(row["source_offset"], 0), int(row["bytes"])
                    if row["purpose"] == "file":
                        files.add(name)
                        self.assertEqual((start, size), (0, len(data)))
                    if row["purpose"] in ("emi", "emi-date"):
                        count += 1
                    self.assertLessEqual(start + size, len(data))
                    self.assertEqual(hashlib.sha256(data[start:start + size]).hexdigest(),
                                     row["sha256"])
            self.assertEqual(files, set(pack.stock_material.WIFI))
            self.assertEqual(count, 4)
            with self.assertRaises(ValueError):
                pack.station_packages.verify(nodes, False)
            for name in (*pack.station_packages.FILES, pack.station_packages.HOOK):
                bad = nodes.copy()
                bad.pop(name)
                with self.assertRaises(ValueError):
                    pack.station_packages.verify(bad, True)
        if factory:
            with self.assertRaises(ValueError):
                pack.gpu_material.verify(nodes, None)
            bad = nodes.copy()
            bad[pack.gpu_material.PATH] = replace(nodes[pack.gpu_material.PATH], data=b"bad")
            with self.assertRaises(ValueError):
                pack.gpu_material.verify(bad, factory)

    def test_control_only_changes_linux_arguments(self):
        base = Path(os.environ["BL8000_BASE"])
        apks = Path(os.environ["BL8000_APKS"])
        fixture = bytes(56) + b"ARM\x64" + bytes(4)
        regular = pack.split_boot(pack.assemble(base, fixture, example_elf(), apks))
        keep = pack.split_boot(pack.assemble(base, fixture, example_elf(), apks, keep_overlay=True))
        usb2 = pack.split_boot(pack.assemble(base, fixture, example_elf(), apks, usb2_only=True))
        self.assertEqual(regular[1:], usb2[1:])
        direct = pack.split_boot(pack.assemble(base, fixture, example_elf(), apks,
                                               usb2_only=True, native=True))
        self.assertEqual(direct[1:], usb2[1:])
        self.assertEqual(direct[0][:64], usb2[0][:64])
        self.assertEqual(direct[0][576:], usb2[0][576:])
        check_image.check_cmdline(direct[0], False, True, native=True)
        with self.assertRaisesRegex(ValueError, "LK parameters"):
            check_image.check_cmdline(direct[0], False, True)
        for opts in (dict(usb2_only=False), dict(usb="acm"), dict(usb="ecm"),
                     dict(keep_overlay=True), dict(manual_iram=True)):
            with self.assertRaisesRegex(ValueError, "native needs"):
                pack.assemble(base, fixture, example_elf(), apks, native=True,
                              **dict({"usb2_only": True}, **opts))
        for opts in (dict(mode="acm"), dict(mode="ncm", power_lab=True),
                     dict(mode="ncm", expected_iram=b"x")):
            with self.assertRaisesRegex(ValueError, "native only"):
                check_image.verify(pack.join_boot(*direct), usb2_only=True, native=True, **opts)
        check_image.check_cmdline(usb2[0], False, True)
        with self.assertRaisesRegex(ValueError, "LK parameters"):
            check_image.check_cmdline(usb2[0], False)
        manual = pack.split_boot(pack.assemble(base, fixture, example_elf(), apks, manual_iram=True))
        manual_nodes = pack.parse_newc(pack.gunzip(manual[2]))
        self.assertNotIn(pack.TOUCH_PATH, manual_nodes)
        check_image.check_touch_node(manual_nodes, True)
        with self.assertRaisesRegex(ValueError, "Ilitek payload"):
            check_image.check_touch_node(manual_nodes, False)
        self.assertEqual(regular[1:], keep[1:])
        self.assertEqual(regular[0][:64], keep[0][:64])
        self.assertEqual(regular[0][576:], keep[0][576:])
        for header, flag in ((regular[0], False), (keep[0], True)):
            self.assertEqual(header[0x52:0x54], b"64")
            check_image.check_cmdline(header, flag)
            with self.assertRaisesRegex(ValueError, "LK parameters"):
                check_image.check_cmdline(header, not flag)

    def test_in_memory(self):
        base = Path(os.environ["BL8000_BASE"])
        apks = Path(os.environ["BL8000_APKS"])
        header, ramdisk, dtb = pack.donor(base)
        if base.is_file():
            original_boot = base.read_bytes()
            kernel = pack.split_boot(original_boot)[1]
            self.assertEqual(pack.join_boot(header, kernel, ramdisk, dtb), original_boot)
        else:
            kernel = bytes(56) + b"ARM\x64" + bytes(4)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for (name, _, _), data in zip(pack.BASE_PARTS, (header, ramdisk, dtb)):
                (root / name).write_bytes(data)
            self.assertEqual(pack.donor(root), (header, ramdisk, dtb))
            (root / "board.dt").write_bytes(dtb[:-1] + bytes([dtb[-1] ^ 1]))
            with self.assertRaisesRegex(ValueError, "SHA-256"):
                pack.donor(root)
        original = gzip.decompress(ramdisk)
        before = pack.parse_newc(original)
        self.assertEqual(pack.write_newc(before), original)
        self.assertEqual(len(before), 516)
        with tempfile.TemporaryDirectory() as tmp:
            assets = Path(tmp)
            for name in ("init", "phone-collect", "phone-check", "phone-refresh-check", "usb.sh", "ssh.sh", "sshd_config", "mdev.conf"):
                (assets / name).write_bytes(b"# " + name.encode() + b"\n")
            for mode, key in (("ncm", None), ("ncm", KEY), ("ecm", KEY), ("acm", None)):
                with self.subTest(mode=mode):
                    image = pack.assemble(base, kernel, example_elf(), apks, mode, key, assets)
                    new, zipped, archive, tree = pack.split_boot(image)
                    self.assertEqual(dtb, tree)
                    self.assertEqual(gzip.decompress(zipped), kernel)
                    for a, b in ((0, 8), (12, 16), (20, 64), (596, 2048)):
                        self.assertEqual(header[a:b], new[a:b])
                    self.assertEqual(new[64:576].rstrip(b"\0"),
                                     header[64:576].rstrip(b"\0") +
                                     b" console=tty0 consoleblank=0 fbcon=font:SUN12x22")
                    self.assertEqual(new[64:576].rstrip(b"\0"), check_image.CMDLINE)
                    self.assertEqual(new[0x52:0x54], b"64")
                    self.assertEqual(new[576:596], hashlib.sha1(
                        b"".join(s + len(s).to_bytes(4, "little")
                                 for s in (zipped, archive, b"", b"", dtb)),
                        usedforsecurity=False).digest())
                    nodes = pack.parse_newc(gzip.decompress(archive))
                    check_image.check_touch_node(nodes, False)
                    self.assertEqual(nodes[pack.TOUCH_PATH].data, pack.touch_payload(base))
                    with self.assertRaisesRegex(ValueError, "SPI firmware"):
                        check_image.check_touch_node(nodes, True)
                    with self.assertRaisesRegex(ValueError, "Ilitek payload"):
                        pack.check_touch(bytes(pack.TOUCH_SIZE))
                    changed = {"init", "etc/passwd", "etc/shadow", "etc/group", "var/empty"}
                    for path in before.keys() - changed:
                        self.assertEqual(before[path], nodes[path], path)
                    self.assertEqual(nodes["etc/bl8000/usb"].data, mode.encode() + b"\n")
                    auth = nodes.get("etc/bl8000/authorized_keys")
                    if key is None:
                        self.assertIsNone(auth)
                    else:
                        self.assertEqual((auth.mode, auth.data), (0o100644, KEY + b"\n"))
                    self.assertEqual(nodes["sbin/phone"].data, example_elf())
                    self.assertEqual(nodes["etc/ssh/sshd_config"].mode, 0o100600)
                    self.assertEqual(nodes["etc/mdev.conf"].mode, 0o100644)
                    self.assertEqual(nodes["var/empty"].mode, 0o40755)
                    for name in ("init", "lib/bl8000/usb.sh", "lib/bl8000/ssh.sh", "sbin/phone",
                                 "sbin/phone-collect", "sbin/phone-check", "sbin/phone-refresh-check"):
                        self.assertEqual(nodes[name].mode, 0o100755)
                    self.assertEqual(nodes["sbin/phone-check"].data, b"# phone-check\n")
                    self.assertEqual(nodes["sbin/phone-refresh-check"].data, b"# phone-refresh-check\n")
                    for path, data in pack.ssh_programs(apks):
                        self.assertEqual(nodes[path].mode, 0o100755)
                        self.assertEqual(nodes[path].data, data)
                    for path, dev in (("dev/console", (5, 1)), ("dev/null", (1, 3)),
                                      ("dev/kmsg", (1, 11))):
                        node = nodes[path]
                        self.assertTrue(stat.S_ISCHR(node.mode))
                        self.assertEqual((node.rmajor, node.rminor), dev)
                    home = nodes["home/lab"]
                    self.assertEqual((home.mode, home.uid, home.gid), (0o40700, 2200, 2200))
                    self.assertIn(b"lab:x:2200:2200:", nodes["etc/passwd"].data)
                    self.assertIn(b"lab:x:2200:\n", nodes["etc/group"].data)
                    self.assertIn(b"lab:*:::::::\n", nodes["etc/shadow"].data)


if __name__ == "__main__":
    unittest.main()
