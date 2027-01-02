#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Read-only, offline checks for the BL8000 boot profiles."""
import argparse
import hashlib
import re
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
INPUT_TOUCHSCREEN PINCTRL_MT6877 OF_GPIO CRC32
IIO MEDIATEK_MT6577_AUXADC MT6359P_BL8000_BATTERY I2C_MTK BL8000_SC8541_STATUS BL8000_NANOHUB
BL8000_GAUGE_SOC BL8000_POWER EXTCON_MTK_USB TCPC_MT6360 USB_MTU3_DUAL_ROLE
MEDIATEK_WATCHDOG WATCHDOG_HANDLE_BOOT_ENABLED BL8000_WDK_STATUS
MTK_TINYSYS_SCP_RV_SUPPORT SYSCON_REBOOT_MODE UNIX98_PTYS SIGNALFD
USB_MTU3_MT6877 USB_CONFIGFS_ACM USB_CONFIGFS_NCM USB_CONFIGFS_ECM
USB_F_NCM USB_F_ECM USB_F_ACM USB_U_ETHER NET INET UNIX SECCOMP_FILTER
CONFIGFS_FS PROC_FS SYSFS TMPFS UEVENT_HELPER
FB FB_BL8000_LK FB_DEFERRED_IO FB_SYS_FOPS COMMON_CLK_MT6877_DISPSYS
BACKLIGHT_LCD_SUPPORT BACKLIGHT_CLASS_DEVICE BACKLIGHT_BL8000 BL8000_DSI_BLANK
DRM DRM_KMS_HELPER DRM_BL8000_LK DRM_BL8000_NATIVE VT VT_CONSOLE FRAMEBUFFER_CONSOLE
FONT_SUN12x22 MTK_PMQOS MT6877_HELIO_DVFSRC MEDIATEK_DRAMC
PM CPU_IDLE CPU_IDLE_GOV_MTK_MENU MTK_LPM_MT6877 THERMAL MTK_LVTS_MT6877
SUSPEND SUSPEND_FREEZER RTC_DRV_MT6358 BL8000_SYSTEM_SLEEP ARM_MTK_NEW_ARCH_CPUIDLE
BL8000_SIM REGULATOR_MT6359P
BL8000_MD1 MTK_CCCI_DEVICES MTK_ECCCI_DRIVER BL8000_MD_SCP MTK_DEVINFO
MTK_NET_CCMNI IPV6
EXT4_FS BL8000_NVDATA_RO
SOUND SND SND_PCM SND_DYNAMIC_MINORS SND_SOC SND_SOC_MT6877 COMMON_CLK_MT6877_AUDIOSYS
SND_SOC_MT6359 SND_SOC_MT6877_MT6359 MTK_PMIC_WRAP REGULATOR
SND_SOC_AW88394 CRYPTO CRYPTO_SHA256 FW_LOADER
BL8000_MD_VOICE
COMMON_CLK_MT6877_MFGCFG MTK_MT6877_CPU_COOLING BL8000_GPU_POWER
BL8000_GPU_JM SYNC_FILE DMA_SHARED_BUFFER ARM64_4K_PAGES
MTK_BL8000_CONNFEM MTK_BL8000_CONNINFRA MT6877_CLKBUF MEDIATEK_EMI
MTK_BL8000_WMT
WIRELESS PACKET WLAN WLAN_VENDOR_MEDIATEK CFG80211 MTK_BL8000_WLAN
NETFILTER NETFILTER_ADVANCED NF_CONNTRACK NF_CONNTRACK_MARK NF_CT_NETLINK NF_NAT_IPV4
NF_TABLES NF_TABLES_IPV4 NFT_CT NFT_CHAIN_NAT_IPV4 NFT_MASQ NFT_MASQ_IPV4
CFG80211_REQUIRE_SIGNED_REGDB CFG80211_USE_KERNEL_REGDB_KEYS HAVE_GENERIC_DMA_COHERENT
MT635X_AUXADC POWER_SUPPLY MT6360_PMU_CHARGER_TYPE_DETECT MTK_EXTERNAL_CHARGER_TYPE_DETECT
SHMEM MEMFD_CREATE EPOLL TIMERFD EVENTFD SCSI_UFS_MEDIATEK USB_HID HID_GENERIC
""".split()
versions = re.findall(r'^#define BL8000_RELEASE "(0\.[0-9]+(?:\.[0-9]+)?)"$',
                      (Path(__file__).with_name("version.h")).read_text(), re.M)
pack.require(len(versions) == 1, "missing or ambiguous board release")
RELEASE = versions[0]
KERNEL = "4.19.191-bl8000-" + RELEASE
POWER_LAB = ("USB_XHCI_HCD", "USB_XHCI_MTK", "BL8000_POWER_LAB", "BL8000_PORT_LAB")
SPI_TOUCH = ("SPI", "SPI_MASTER", "SPI_MT65XX", "TOUCHSCREEN_BL8000_ILI_LEGACY", "FW_LOADER")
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


def check_profile(config, experimental=False, power_lab=False):
    pack.require(not (experimental and power_lab), "IRAM and power profiles are exclusive")
    settings = set(config.decode().splitlines())
    pack.require([s for s in config.decode().splitlines() if s.startswith("CONFIG_MTK_MD1_SUPPORT=")]
                 == ["CONFIG_MTK_MD1_SUPPORT=25"],
                 "wrong MD1 radio capability index")
    touch = ["TOUCHSCREEN_BL8000_ILI"] if experimental else list(SPI_TOUCH)
    if power_lab:
        touch.extend(POWER_LAB)
    missing = [n for n in REQUIRED + touch if f"CONFIG_{n}=y" not in settings]
    pack.require(not missing, f"missing built-ins: {missing}")
    for line in settings:
        if line.startswith("CONFIG_EXTRA_FIRMWARE="):
            names = line.split("=", 1)[1].strip('"').split()
            pack.require(not any(Path(name).name == pack.gpu_material.BASENAME for name in names),
                         "conflicting built-in Mali WA")
            pack.require(not any(Path(name).name == pack.TOUCH_NAME for name in names),
                         "conflicting built-in Ilitek payload")
    loader = "CONFIG_TOUCHSCREEN_BL8000_ILI_IRAM"
    pack.require((loader + "=y" in settings) == experimental and loader + "=m" not in settings,
                 "unexpected IRAM profile")
    suffix = "-iram" if experimental else "-lab" if power_lab else ""
    pack.require([s for s in config.decode().splitlines() if s.startswith("CONFIG_LOCALVERSION=")]
                 == [f'CONFIG_LOCALVERSION="-bl8000-{RELEASE}{suffix}"'], "wrong BL8000 release")
    for name in POWER_LAB:
        found = [s for s in config.decode().splitlines() if s.startswith("CONFIG_" + name + "=")]
        pack.require(found == ([f"CONFIG_{name}=y"] if power_lab else []),
                     f"unexpected power profile: {name}")
    incompatible = (("TOUCHSCREEN_BL8000_ILI_LEGACY", "SPI_MT65XX")
                    if experimental else ("TOUCHSCREEN_BL8000_ILI",))
    for n in ("USB_DUMMY_HCD", "INPUT_UINPUT", "DRM_MEDIATEK", "BLK_DEV_SD", "USB_STORAGE",
              "CHR_DEV_SG", "BLK_DEV_BSG", "BLK_DEV_BSGLIB", "DEVTMPFS",
              "DRM_FBDEV_EMULATION", "FRAMEBUFFER_CONSOLE_DEFERRED_TAKEOVER",
              "SPI_SPIDEV", "CFG80211_WEXT", "NL80211_TESTMODE", "BT",
              "DEBUG_FS", "MALI_MIDGARD", "MALI_CSF_SUPPORT", *incompatible):
        pack.require(not {f"CONFIG_{n}=y", f"CONFIG_{n}=m"} & settings,
                     f"unexpected driver or option: {n}")


def check_cmdline(header, keep_overlay, usb2_only=False, eea_marker=b"", native=False):
    expected = CMDLINE + (b" bl8000.keep_overlay=1" if keep_overlay else b"")
    if usb2_only:
        expected += b" bl8000.usb2_only=1"
    expected += eea_marker
    if native:
        pack.require(usb2_only and not keep_overlay, "unexpected native display profile")
        expected += b" bl8000.kms=native"
    pack.require(header[64:576].rstrip(b"\0") == expected and not any(header[608:1632]),
                 "unexpected LK parameters")


def check_iram(raw, expected):
    if expected is None:
        pack.require(ili_profile.MAGIC not in raw, "unrequested IRAM data")
    else:
        pack.require(len(expected) == ili_profile.IMAGE_SIZE and raw.count(expected) == 1,
                     "missing, ambiguous or incorrect factory payload/PID")


def check_touch_node(nodes, experimental):
    path = pack.TOUCH_PATH
    pack.require(not any(p != path and p.startswith("lib/firmware/") and
                         p.endswith("/" + pack.TOUCH_NAME) for p in nodes),
                 "conflicting Ilitek payload path")
    if experimental:
        pack.require(path not in nodes, "unexpected SPI firmware in manual profile")
        return
    node = nodes.get(path)
    pack.require(node and node.mode == 0o100600 and node.uid == node.gid == 0
                 and node.links == 1, "missing or unsafe Ilitek payload")
    for parent in ("lib", "lib/firmware"):
        entry = nodes.get(parent)
        pack.require(entry and stat.S_ISDIR(entry.mode) and entry.uid == entry.gid == 0
                     and not entry.mode & 0o022, f"unsafe /{parent}")
    pack.check_touch(node.data)


def verify_enrollment(nodes, expected_key=None):
    """None inspects an existing image. Empty bytes require manual enrollment."""
    auth = nodes.get("etc/bl8000/authorized_keys")
    if auth is not None:
        pack.require(auth.mode == 0o100644 and auth.uid == auth.gid == 0,
                     "wrong permissions on lab public key")
        pack.require(pack.public_key(auth.data) == auth.data, "bad lab key")
    if expected_key is not None:
        expected = pack.public_key(expected_key) if expected_key else b""
        pack.require((auth.data if auth else b"") == expected, "lab key does not match this build")
    return "one public key" if auth else "enroll via ACM"


def verify(image, mode, config=None, image_raw=None, phone=None, keep_overlay=False,
           expected_iram=None, usb2_only=False, power_lab=False, vendor_img=None, factory_image=None,
           expected_key=None, eea_firmware=None, native=False):
    pack.require(not (expected_iram is not None and power_lab), "ambiguous lab profile")
    header, kernel, ramdisk, dtb = pack.split_boot(image)
    pack.require(not (eea_firmware and (expected_iram is not None or power_lab)),
                 "EEA requires the ordinary RAM profile")
    if native:
        pack.require(mode == "ncm" and expected_iram is None and not power_lab,
                     "native only supported in the ordinary NCM profile")
    check_cmdline(header, keep_overlay, usb2_only,
                  pack.eea_profile.verify(eea_firmware, vendor_img), native)
    for offset, expected in ((12, 0x40080000), (20, 0x51100000), (32, 0x47c80000)):
        pack.require(struct.unpack_from("<I", header, offset)[0] == expected, "load address")
    pack.require(struct.unpack_from("<Q", header, 1652)[0] == 0x47c80000, "DTB address")
    pack.require(hashlib.sha256(dtb).hexdigest() == DTB_HASH, "board DT container changed")
    pack.require(kernel.startswith(b"\x1f\x8b\x08") and not kernel[3] & 0xe0, "LK expects gzip")
    raw = pack.gunzip(kernel)
    pack.require(raw[56:60] == b"ARM\x64" and
                 struct.unpack_from("<Q", raw, 8)[0] == 0x80000, "arm64 header")
    version = KERNEL + ("-iram" if expected_iram is not None else "-lab" if power_lab else "")
    pack.require(f"Linux version {version} ".encode() in raw and b"r383902)" in raw,
                 "unexpected kernel build or compiler")
    check_iram(raw, expected_iram)
    if image_raw is not None:
        pack.require(image_raw == raw, "Image does not match the build")
    embedded = configuration(raw)
    if config is not None:
        pack.require(embedded == config, "IKCONFIG does not match the build")
    check_profile(embedded, expected_iram is not None, power_lab)

    nodes = pack.parse_newc(pack.gunzip(ramdisk))
    check_touch_node(nodes, expected_iram is not None)
    pack.stock_material.verify(nodes, vendor_img)
    pack.station_packages.verify(nodes, vendor_img is not None)
    pack.gpu_material.verify(nodes, factory_image)
    pack.require(nodes["etc/bl8000/usb"].data == (mode + "\n").encode(), "USB profile")
    pack.require(nodes["etc/alpine-release"].data.strip() == b"3.24.3", "Alpine version")
    pack.check_phone(nodes["sbin/phone"].data)
    if phone is not None:
        pack.require(nodes["sbin/phone"].data == phone, "phone binary mismatch")
    for path in ("init", "sbin/phone-collect", "sbin/phone-check", "sbin/phone-refresh-check",
                 "lib/bl8000/usb.sh", "lib/bl8000/ssh.sh", "etc/mdev.conf",
                 "etc/ssh/sshd_config"):
        target = pack.ASSETS / Path(path).name
        pack.require(nodes[path].data == target.read_bytes(), f"wrong content: {path}")
    for path in ("init", "sbin/phone-collect", "sbin/phone-check", "sbin/phone-refresh-check",
                 "lib/bl8000/usb.sh", "lib/bl8000/ssh.sh", "sbin/phone",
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
    return verify_enrollment(nodes, expected_key)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--usb", choices=pack.USB_MODES, required=True)
    parser.add_argument("--keep-overlay", action="store_true")
    parser.add_argument("--usb2-only", action="store_true")
    parser.add_argument("--native", action="store_true")
    parser.add_argument("--power-lab", action="store_true")
    parser.add_argument("--config", type=Path)
    parser.add_argument("--raw", type=Path)
    parser.add_argument("--phone", type=Path)
    pairing = parser.add_mutually_exclusive_group()
    pairing.add_argument("--authorized-key", type=Path)
    pairing.add_argument("--no-authorized-key", action="store_true")
    parser.add_argument("--eea-firmware", type=Path)
    parser.add_argument("--vendor-img", type=Path)
    parser.add_argument("--factory-image", type=Path)
    parser.add_argument("--iram-report", type=Path)
    parser.add_argument("--iram-firmware", type=Path)
    a = parser.parse_args()
    try:
        pack.require(bool(a.iram_report) == bool(a.iram_firmware),
                     "supply both --iram-report and --iram-firmware")
        expected = ili_profile.profile(a.iram_report, a.iram_firmware) if a.iram_report else None
        expected_key = pack.read(a.authorized_key, 8192) if a.authorized_key else (
            b"" if a.no_authorized_key else None)
        data = pack.read(a.image, pack.SLOT_SIZE)
        result = verify(data, a.usb, a.config and a.config.read_bytes(),
                        a.raw and a.raw.read_bytes(), a.phone and a.phone.read_bytes(),
                        keep_overlay=a.keep_overlay, expected_iram=expected, usb2_only=a.usb2_only,
                        power_lab=a.power_lab, vendor_img=a.vendor_img, factory_image=a.factory_image,
                        expected_key=expected_key, eea_firmware=a.eea_firmware, native=a.native)
        print(f"OK {a.usb} ({result})  {hashlib.sha256(data).hexdigest()}  {a.image.name}")
    except (OSError, KeyError, ValueError, zlib.error, struct.error) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
