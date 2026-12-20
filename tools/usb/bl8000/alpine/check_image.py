#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Read-only, offline checks for the BL8000 0.5 boot profiles."""
import argparse
import hashlib
from pathlib import Path
import sys
import stat
import struct
import zlib

import pack

sys.path.insert(0, str(Path(__file__).resolve().parents[4] / "scripts/bl8000"))
import ili_profile

REQUIRED = """
ARM64 MACH_MT6877 ARM64_4K_PAGES CFI_CLANG LTO_CLANG BLK_DEV_INITRD RD_GZIP
INPUT_EVDEV KEYBOARD_MTK KEYBOARD_GPIO MFD_MT6358 WATCHDOG_SYSFS
INPUT_TOUCHSCREEN TOUCHSCREEN_BL8000_ILI PINCTRL_MT6877 OF_GPIO
IIO MT6359P_BL8000_BATTERY I2C_MTK BL8000_SC8541_STATUS BL8000_NANOHUB
MEDIATEK_WATCHDOG WATCHDOG_HANDLE_BOOT_ENABLED BL8000_WDK_STATUS
MTK_TINYSYS_SCP_RV_SUPPORT SYSCON_REBOOT_MODE UNIX98_PTYS SIGNALFD
USB_MTU3_MT6877 USB_CONFIGFS_ACM USB_CONFIGFS_NCM USB_CONFIGFS_ECM
USB_F_NCM USB_F_ECM USB_F_ACM USB_U_ETHER NET INET UNIX SECCOMP_FILTER
CONFIGFS_FS PROC_FS SYSFS TMPFS UEVENT_HELPER
FB FB_BL8000_LK FB_DEFERRED_IO FB_SYS_FOPS COMMON_CLK_MT6877_DISPSYS
BACKLIGHT_LCD_SUPPORT BACKLIGHT_CLASS_DEVICE BACKLIGHT_BL8000 BL8000_DSI_BLANK
DRM DRM_KMS_HELPER DRM_BL8000_LK VT VT_CONSOLE FRAMEBUFFER_CONSOLE
FONT_SUN12x22 MTK_PMQOS MT6877_HELIO_DVFSRC MEDIATEK_DRAMC
PM CPU_IDLE CPU_IDLE_GOV_MTK_MENU MTK_LPM_MT6877 THERMAL MTK_LVTS_MT6877
MT635X_AUXADC POWER_SUPPLY MT6360_PMU_CHARGER_TYPE_DETECT MTK_EXTERNAL_CHARGER_TYPE_DETECT
SHMEM MEMFD_CREATE EPOLL TIMERFD EVENTFD SCSI_UFS_MEDIATEK USB_HID HID_GENERIC
""".split()
DTB_HASH = "f77e9bf3991b1ce7e807b73a755fdfc22ef381b2442eee1a1c2ef56561e58b10"
CMDLINE = (b"bootopt=64S3,32N2,64N2 buildvariant=user init=/init"
           b" console=tty0 consoleblank=0 fbcon=font:SUN12x22")


def configuration(raw):
    start = raw.find(b"IKCFG_ST\x1f\x8b\x08")
    pack.require(start >= 0, "missing compressed IKCONFIG")
    decoder = zlib.decompressobj(31)
    config = decoder.decompress(raw[start + 8:], 1024 * 1024)
    pack.require(decoder.eof and decoder.unused_data.startswith(b"IKCFG_ED"),
                 "invalid embedded configuration")
    return config


def check_profile(config, experimental=False):
    settings = set(config.decode().splitlines())
    missing = [n for n in REQUIRED if f"CONFIG_{n}=y" not in settings]
    pack.require(not missing, f"missing built-ins: {missing}")
    loader = "CONFIG_TOUCHSCREEN_BL8000_ILI_IRAM"
    pack.require((loader + "=y" in settings) == experimental and loader + "=m" not in settings,
                 "unexpected IRAM profile")
    if experimental:
        pack.require('CONFIG_CRC32=y' in settings and
                     'CONFIG_LOCALVERSION="-bl8000-0.5-iram"' in settings, "wrong IRAM configuration")
    for n in ("USB_DUMMY_HCD", "INPUT_UINPUT", "DRM_MEDIATEK", "BLK_DEV_SD", "USB_XHCI_HCD",
              "DRM_FBDEV_EMULATION", "FRAMEBUFFER_CONSOLE_DEFERRED_TAKEOVER",
              "SPI_MT65XX", "SPI_SPIDEV"):
        pack.require(not {f"CONFIG_{n}=y", f"CONFIG_{n}=m"} & settings,
                     f"unexpected driver or option: {n}")


def check_cmdline(header, keep_overlay):
    expected = CMDLINE + (b" bl8000.keep_overlay=1" if keep_overlay else b"")
    pack.require(header[64:576].rstrip(b"\0") == expected and not any(header[608:1632]),
                 "unexpected LK parameters")


def check_iram(raw, expected):
    if expected is None:
        pack.require(ili_profile.MAGIC not in raw, "unrequested IRAM data")
    else:
        pack.require(len(expected) == ili_profile.IMAGE_SIZE and raw.count(expected) == 1,
                     "missing, ambiguous or incorrect factory payload/PID")


def verify(image, mode, config=None, image_raw=None, phone=None, keep_overlay=False,
           expected_iram=None):
    header, kernel, ramdisk, dtb = pack.split_boot(image)
    check_cmdline(header, keep_overlay)
    for offset, expected in ((12, 0x40080000), (20, 0x51100000), (32, 0x47c80000)):
        pack.require(struct.unpack_from("<I", header, offset)[0] == expected, "load address")
    pack.require(struct.unpack_from("<Q", header, 1652)[0] == 0x47c80000, "DTB address")
    pack.require(hashlib.sha256(dtb).hexdigest() == DTB_HASH, "board DT container changed")
    pack.require(kernel.startswith(b"\x1f\x8b\x08") and not kernel[3] & 0xe0, "LK expects gzip")
    raw = pack.gunzip(kernel)
    pack.require(raw[56:60] == b"ARM\x64" and
                 struct.unpack_from("<Q", raw, 8)[0] == 0x80000, "arm64 header")
    version = ili_profile.KERNEL + ("-iram" if expected_iram is not None else "")
    pack.require(f"Linux version {version} ".encode() in raw and b"r383902)" in raw,
                 "unexpected kernel build or compiler")
    check_iram(raw, expected_iram)
    if image_raw is not None:
        pack.require(image_raw == raw, "Image does not match the build")
    embedded = configuration(raw)
    if config is not None:
        pack.require(embedded == config, "IKCONFIG does not match the build")
    check_profile(embedded, expected_iram is not None)

    nodes = pack.parse_newc(pack.gunzip(ramdisk))
    pack.require(nodes["etc/bl8000/usb"].data == (mode + "\n").encode(), "USB profile")
    pack.require(nodes["etc/alpine-release"].data.strip() == b"3.24.3", "Alpine version")
    pack.check_phone(nodes["sbin/phone"].data)
    if phone is not None:
        pack.require(nodes["sbin/phone"].data == phone, "phone binary mismatch")
    for path in ("init", "sbin/phone-collect", "lib/bl8000/usb.sh", "lib/bl8000/ssh.sh", "etc/mdev.conf",
                 "etc/ssh/sshd_config"):
        target = pack.ASSETS / Path(path).name
        pack.require(nodes[path].data == target.read_bytes(), f"wrong content: {path}")
    for path in ("init", "sbin/phone-collect", "lib/bl8000/usb.sh", "lib/bl8000/ssh.sh", "sbin/phone",
                 "usr/bin/ssh-keygen", "usr/sbin/sshd", "usr/lib/ssh/sshd-auth",
                 "usr/lib/ssh/sshd-session"):
        n = nodes[path]
        pack.require(n.mode == 0o100755 and n.uid == n.gid == 0, f"bad mode: {path}")
    for path, node in nodes.items():
        pack.require(not path.startswith(("testmods/", "test-init", "tester", "etc/ssh/ssh_host_",
                                          "run/bl8000/", "root/.ssh/")), f"unexpected {path}")
        if stat.S_ISREG(node.mode) and path not in ("usr/sbin/sshd", "usr/bin/ssh-keygen",
                                                    "usr/lib/ssh/sshd-auth", "usr/lib/ssh/sshd-session"):
            pack.require(b"-----BEGIN OPENSSH PRIVATE KEY-----" not in node.data, path)
    auth = nodes.get("etc/bl8000/authorized_keys")
    if auth:
        pack.require(pack.public_key(auth.data) == auth.data, "bad lab key")
    return "one public key" if auth else "enroll via ACM"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--usb", choices=pack.USB_MODES, required=True)
    parser.add_argument("--keep-overlay", action="store_true")
    parser.add_argument("--config", type=Path)
    parser.add_argument("--raw", type=Path)
    parser.add_argument("--phone", type=Path)
    parser.add_argument("--iram-report", type=Path)
    parser.add_argument("--iram-firmware", type=Path)
    a = parser.parse_args()
    try:
        pack.require(bool(a.iram_report) == bool(a.iram_firmware),
                     "supply both --iram-report and --iram-firmware")
        expected = ili_profile.profile(a.iram_report, a.iram_firmware) if a.iram_report else None
        data = pack.read(a.image, pack.SLOT_SIZE)
        result = verify(data, a.usb, a.config and a.config.read_bytes(),
                        a.raw and a.raw.read_bytes(), a.phone and a.phone.read_bytes(),
                        keep_overlay=a.keep_overlay, expected_iram=expected)
        print(f"OK {a.usb} ({result})  {hashlib.sha256(data).hexdigest()}  {a.image.name}")
    except (OSError, KeyError, ValueError, zlib.error, struct.error) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
