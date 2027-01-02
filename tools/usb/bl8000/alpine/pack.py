#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Repack the pinned BL8000 Android boot v2 image, entirely in memory."""

import argparse
import base64
import gzip
import hashlib
import io
import os
from pathlib import Path, PurePosixPath
import re
import stat
import struct
import tarfile
import tempfile
import zlib
from dataclasses import dataclass, replace

import eea_profile
import stock_material
import station_packages
import gpu_material


BASE_SHA256 = "029ecb36eb58751788119ff1a9ed40654fd0229d79b44774d6c826021b72fcab"
BASE_PARTS = (
    ("boot-header.bin", 2048, "860c268fec267f3b2529757c802b53d76356e99ef351c01a830571c7350afb7a"),
    ("alpine.cpio.gz", 4030323, "86e1260adfd9c3a71d5197482ea7ed2291e0dd519396db06264335d21a408967"),
    ("board.dt", 189717, "f77e9bf3991b1ce7e807b73a755fdfc22ef381b2442eee1a1c2ef56561e58b10"),
)
APKS = {
    "openssh-server-10.3_p1-r2.apk": (
        "51d8d9821c862a71502d67e650b3c94da0e2a4c5e6175a227bc0db8a189dfbfd",
        ("usr/sbin/sshd", "usr/lib/ssh/sshd-auth", "usr/lib/ssh/sshd-session"),
    ),
    "openssh-keygen-10.3_p1-r2.apk": (
        "c7ba694e102891f34cc53f143356ec28f961d5e98ac58e6333bec352bffed452",
        ("usr/bin/ssh-keygen",),
    ),
}
SLOT_SIZE = 64 * 1024 * 1024
PAGE = 2048
USB_MODES = ("ncm", "ecm", "acm")
CONSOLE = b" console=tty0 consoleblank=0 fbcon=font:SUN12x22"
ASSETS = Path(__file__).resolve().parent
TOUCH_NAME = "bl8000-ili.bin"
TOUCH_PATH = "lib/firmware/" + TOUCH_NAME
TOUCH_SHA256 = "81c2008154821a569a6cc80fb841aee38270c678bd5662ed1b46db9d27e1583d"
TOUCH_SIZE = 0x16200


def check_touch(data):
    require(len(data) == TOUCH_SIZE and hashlib.sha256(data).hexdigest() == TOUCH_SHA256,
            "wrong BL8000 Ilitek payload (expected 90624 bytes from the verified stock Image)")
    return data


def touch_payload(base):
    # Support the kit layout and a local directory alongside the original donor.
    opt = os.environ.get("BL8000_ILI_FIRMWARE")
    if opt:
        path = Path(opt)
    else:
        require(isinstance(base, Path), "set BL8000_ILI_FIRMWARE for an in-memory donor")
        path = (base if base.is_dir() else base.parent) / TOUCH_NAME
    require(path.is_file(), f"missing {path}, supply the BL8000-0.6 kit or set BL8000_ILI_FIRMWARE")
    return check_touch(read(path, TOUCH_SIZE))


def require(condition, message):
    if not condition:
        raise ValueError(message)


def read(path, limit):
    require(path.is_file() and path.stat().st_size <= limit, f"invalid input file {path}")
    with path.open("rb") as stream:
        data = stream.read(limit + 1)
    require(0 < len(data) <= limit, f"invalid size of {path}")
    return data


def gunzip(data):
    stream = zlib.decompressobj(16 + zlib.MAX_WBITS)
    raw = stream.decompress(data, SLOT_SIZE + 1)
    require(stream.eof and not stream.unused_data and len(raw) <= SLOT_SIZE,
            "expected one complete gzip member up to 64 MiB")
    return raw


def kernel_gzip(kernel):
    # LK's 64-bit path expects a gzip header before jumping to Linux.
    compressed = kernel.startswith(b"\x1f\x8b")
    raw = gunzip(kernel) if compressed else kernel
    require(not raw.startswith(b"\x1f\x8b"), "double gzip kernel")
    require(len(raw) >= 64 and raw[56:60] == b"ARM\x64", "expected an arm64 Image")
    return kernel if compressed else gzip.compress(raw, mtime=0)


def boot_id(kernel, ramdisk, dtb):
    # Android v2 includes zero sizes for second and recovery_dtbo.
    digest = hashlib.sha1(usedforsecurity=False)
    for data in (kernel, ramdisk, b"", b"", dtb):
        digest.update(data)
        digest.update(struct.pack("<I", len(data)))
    return digest.digest()


def split_boot(image):
    header = image[:PAGE]
    require(len(header) == PAGE and header[:8] == b"ANDROID!", "bad boot header")
    ksize, _, rsize, _, second, _, _, page, version = struct.unpack_from("<9I", header, 8)
    recovery, _, hsize, dsize = struct.unpack_from("<IQII", header, 1632)
    require((version, hsize, page, second, recovery) == (2, 1660, PAGE, 0, 0),
            "unsupported boot layout")
    sections = []
    pos = PAGE
    for size in (ksize, rsize, dsize):
        require(size and pos + size <= len(image), "truncated boot section")
        sections.append(image[pos:pos + size])
        pos += size + (-size % PAGE)
    require(pos == len(image) <= SLOT_SIZE, "unexpected boot length")
    require(header[576:596] == boot_id(*sections), "bad Android boot ID")
    return header, *sections


def join_boot(header, kernel, ramdisk, dtb):
    image = bytearray(header)
    struct.pack_into("<I", image, 8, len(kernel))
    struct.pack_into("<I", image, 16, len(ramdisk))
    image[576:596] = boot_id(kernel, ramdisk, dtb)
    for section in (kernel, ramdisk, dtb):
        image.extend(section)
        image.extend(bytes(-len(section) % PAGE))
    require(len(image) <= SLOT_SIZE, "image exceeds 64 MiB boot partition")
    return bytes(image)


@dataclass(frozen=True)
class Node:
    ino: int
    mode: int
    uid: int = 0
    gid: int = 0
    links: int = 1
    mtime: int = 0
    major: int = 0
    minor: int = 0
    rmajor: int = 0
    rminor: int = 0
    data: bytes = b""


def parse_newc(raw):
    """Read the pinned single newc archive. Never follow or extract its paths."""
    nodes, inodes = {}, set()
    i = 0
    while True:
        header = raw[i:i + 110]
        require(re.fullmatch(rb"070701[0-9a-fA-F]{104}", header), "invalid newc header")
        fields = [int(header[j:j + 8], 16) for j in range(6, 110, 8)]
        ino, mode, uid, gid, links, stamp, size, major, minor, rmaj, rmin, length, check = fields
        i += 110
        name = raw[i:i + length]
        require(1 < length <= 4096 and name.endswith(b"\0") and not check, "invalid newc name")
        path = name[:-1].decode("utf-8")
        start = (i + length + 3) & ~3
        i = (start + size + 3) & ~3
        require(i <= len(raw), "truncated newc entry")
        if path == "TRAILER!!!":
            require(not size and not any(raw[i:]), "unexpected newc trailer")
            return nodes
        rel = PurePosixPath(path)
        require(not rel.is_absolute() and ".." not in rel.parts and str(rel) == path
                and "\0" not in path and path not in nodes, f"invalid or duplicate path {path!r}")
        if path != ".":
            parent = nodes.get(str(rel.parent))
            require(parent and stat.S_ISDIR(parent.mode), f"invalid parent of {path}")
        # All files in the pinned base have exactly one link. Fail closed if
        # another archive attempts to make an injected path alias another file.
        require(ino not in inodes and (links == 1 or stat.S_ISDIR(mode)),
                f"duplicate inode or unexpected hard link at {path}")
        inodes.add(ino)
        nodes[path] = Node(ino, mode, uid, gid, links, stamp, major, minor, rmaj, rmin,
                           raw[start:start + size])


def write_newc(nodes):
    archive = bytearray()
    for path, node in (*nodes.items(), ("TRAILER!!!", Node(0, 0))):
        name = path.encode() + b"\0"
        fields = (node.ino, node.mode, node.uid, node.gid, node.links, node.mtime,
                  len(node.data), node.major, node.minor, node.rmajor, node.rminor, len(name), 0)
        archive.extend(b"070701" + b"".join(b"%08X" % field for field in fields))
        archive.extend(name)
        archive.extend(bytes(-len(archive) % 4))
        archive.extend(node.data)
        archive.extend(bytes(-len(archive) % 4))
    archive.extend(bytes(-len(archive) % 512))
    return bytes(archive)


def check_phone(data):
    """Allow static ELF64 executables and static PIE without shared libraries."""
    require(len(data) >= 64 and data[:7] == b"\x7fELF\x02\x01\x01", "phone must be ELF64 LE")
    kind, machine, version, entry, offset = struct.unpack_from("<HHIQQ", data, 16)
    hsize, stride, count = struct.unpack_from("<HHH", data, 52)
    require(kind in (2, 3) and machine == 183 and version == 1, "phone must be AArch64")
    require(hsize == 64 and stride == 56 and count and offset >= 64
            and offset + stride * count <= len(data), "invalid phone program headers")
    executable = False
    for i in range(count):
        tag, flags, pos, addr, _, size, mem, _ = struct.unpack_from(
            "<II6Q", data, offset + stride * i)
        require(pos + size <= len(data), "truncated phone ELF segment")
        require(tag != 3, "phone must be static (PT_INTERP)")
        if tag == 2:  # PT_DYNAMIC can also occur in static PIE.
            require(size % 16 == 0, "invalid phone dynamic table")
            for key, _ in struct.iter_unpack("<qQ", data[pos:pos + size]):
                require(key != 1, "phone must be static (DT_NEEDED)")
        if tag == 1:
            require(size <= mem, "invalid phone PT_LOAD")
            if flags & 1 and addr <= entry < addr + size:
                executable = True
    require(executable, "phone entry is outside executable segments")


def public_key(data):
    # Only a plain public key, no authorized_keys options or extra records.
    line = data.removesuffix(b"\n").removesuffix(b"\r")
    require(not re.search(rb"[\x00-\x08\x0a-\x1f\x7f]", line), "expected one public key")
    fields = line.split(None, 2)
    require(len(fields) >= 2 and fields[0] == b"ssh-ed25519", "expected an ssh-ed25519 key")
    blob = base64.b64decode(fields[1], validate=True)
    require(len(blob) == 51 and blob.startswith(b"\0\0\0\x0bssh-ed25519\0\0\0\x20")
            and base64.b64encode(blob) == fields[1] and any(blob[-32:]), "invalid Ed25519 blob")
    return b"ssh-ed25519 " + fields[1] + b"\n"


def ssh_programs(directory):
    # The Alpine APK v2 streams contain signature, metadata and data tar
    # members. Pin the whole package before parsing and never run its hooks.
    for name, (digest, paths) in APKS.items():
        apk = read(directory / name, 2 * 1024 * 1024)
        require(hashlib.sha256(apk).hexdigest() == digest, f"SHA-256 mismatch for {name}")
        with tarfile.open(fileobj=io.BytesIO(apk), mode="r:gz", ignore_zeros=True) as archive:
            for path in paths:
                item = archive.getmember(path)
                require(item.isfile() and item.mode == 0o755, f"invalid APK entry {path}")
                yield path, archive.extractfile(item).read()


def populate(nodes, phone, usb, key, apks, assets, touch, vendor_img=None, factory_image=None):
    check_phone(phone)
    require(usb in USB_MODES, "invalid USB mode")
    next_ino = max(n.ino for n in nodes.values()) + 1

    def add(path, data=b"", mode=0o755, kind=stat.S_IFREG, owner=0, device=(0, 0)):
        nonlocal next_ino
        require(path not in nodes, f"refusing to overwrite {path}")
        parent = str(PurePosixPath(path).parent)
        if parent not in nodes:
            add(parent, kind=stat.S_IFDIR)
        require(stat.S_ISDIR(nodes[parent].mode), f"invalid parent of {path}")
        nodes[path] = Node(next_ino, kind | mode, owner, owner, 2 if kind == stat.S_IFDIR else 1,
                           rmajor=device[0], rminor=device[1], data=data)
        next_ino += 1

    # Limit modifications to the original init, the three account files and
    # the permissions of Alpine's existing privilege separation directory.
    nodes["init"] = replace(nodes["init"], mode=stat.S_IFREG | 0o755,
                            data=read(assets / "init", 65536))
    empty = nodes["var/empty"]
    require(stat.S_ISDIR(empty.mode) and empty.uid == empty.gid == 0, "invalid /var/empty")
    nodes["var/empty"] = replace(empty, mode=stat.S_IFDIR | 0o755)
    for path, record in (
        ("etc/passwd", b"lab:x:2200:2200:BL8000 lab:/home/lab:/bin/sh\n"),
        ("etc/group", b"lab:x:2200:\n"),
        ("etc/shadow", b"lab:*:::::::\n"),
    ):
        base = nodes[path]
        require(stat.S_ISREG(base.mode) and base.data.endswith(b"\n"), f"unexpected {path}")
        for line in base.data.splitlines():
            fields = line.split(b":")
            require(fields[0] != b"lab" and (path == "etc/shadow" or fields[2] != b"2200"),
                    f"lab name or ID already in {path}")
        nodes[path] = replace(base, data=base.data + record)
    add("home/lab", mode=0o700, kind=stat.S_IFDIR, owner=2200)
    add("sbin/phone", phone)
    if touch is not None:
        for path in ("lib", "lib/firmware"):
            parent = nodes.get(path)
            require(parent and stat.S_ISDIR(parent.mode) and parent.uid == parent.gid == 0
                    and not parent.mode & 0o022, f"unsafe /{path}")
        add(TOUCH_PATH, check_touch(touch), 0o600)
    # Only the immutable manufacturer payloads from a checked local
    # vendor.img. No scan of $PWD, phone partitions or calibration inputs.
    for path, data in stock_material.payloads(vendor_img).items():
        add(path, data, 0o600)
    if factory_image is not None:
        add(gpu_material.PATH, gpu_material.payload(factory_image), 0o600)
    add("sbin/phone-collect", read(assets / "phone-collect", 65536))
    add("sbin/phone-check", read(assets / "phone-check", 65536))
    add("sbin/phone-refresh-check", read(assets / "phone-refresh-check", 65536))
    add("etc/mdev.conf", read(assets / "mdev.conf", 65536), 0o644)
    for script in ("usb.sh", "ssh.sh"):
        add("lib/bl8000/" + script, read(assets / script, 65536))
    add("etc/bl8000/usb", usb.encode() + b"\n", 0o644)
    if key is not None:
        add("etc/bl8000/authorized_keys", public_key(key), 0o644)
    add("etc/ssh/sshd_config", read(assets / "sshd_config", 65536), 0o600)
    for path, data in ssh_programs(apks):
        add(path, data)
    if vendor_img is not None:
        for path, data, mode in station_packages.files(apks, read):
            add(path, data, mode)
        add(station_packages.HOOK, station_packages.TARGET, 0o777, stat.S_IFLNK)
    station_packages.verify(nodes, vendor_img is not None)
    for name, mode, device in (("console", 0o600, (5, 1)), ("null", 0o666, (1, 3)),
                               ("kmsg", 0o600, (1, 11))):
        add("dev/" + name, mode=mode, kind=stat.S_IFCHR, device=device)


def donor(base):
    """Accept the original pinned image or just its three reusable sections."""
    if isinstance(base, Path):
        if base.is_dir():
            parts = []
            for name, size, digest in BASE_PARTS:
                data = read(base / name, size)
                require(len(data) == size and hashlib.sha256(data).hexdigest() == digest,
                        f"bad donor section SHA-256: {name}")
                parts.append(data)
            return tuple(parts)
        base = read(base, SLOT_SIZE)
    require(hashlib.sha256(base).hexdigest() == BASE_SHA256, "unexpected base image SHA-256")
    header, _, ramdisk, dtb = split_boot(base)
    return header, ramdisk, dtb


def assemble(base, kernel, phone, apks, usb="ncm", key=None, assets=ASSETS,
             keep_overlay=False, manual_iram=False, usb2_only=False, vendor_img=None,
             factory_image=None, eea_firmware=None, native=False):
    header, ramdisk, dtb = donor(base)
    original = header[64:576].rstrip(b"\0")
    args = original + CONSOLE
    if keep_overlay:
        args += b" bl8000.keep_overlay=1"
    if usb2_only:
        args += b" bl8000.usb2_only=1"
    require(not (manual_iram and eea_firmware), "EEA requires the ordinary RAM profile")
    args += eea_profile.verify(eea_firmware, vendor_img)
    if native:
        require(usb == "ncm" and usb2_only and not manual_iram and not keep_overlay,
                "native needs ordinary NCM USB2 with one LK layer")
        args += b" bl8000.kms=native"
    require(len(args) < 512 and not any(header[608:1632]),
            "unexpected command line capacity")
    # Retain bootopt and its LK parsing position. No other header flags change.
    header = header[:64] + args.ljust(512, b"\0") + header[576:]
    compressed = kernel_gzip(kernel)
    nodes = parse_newc(gunzip(ramdisk))
    populate(nodes, phone, usb, key, apks, assets,
             None if manual_iram else touch_payload(base), vendor_img, factory_image)
    archive = write_newc(nodes)
    require(parse_newc(archive) == nodes, "newc verification failed")
    return join_boot(header, compressed, gzip.compress(archive, mtime=0), dtb)


def publish(path, data):
    # Publish only a complete image, without replacing an existing path.
    with tempfile.NamedTemporaryFile(dir=path.parent) as tmp:
        tmp.write(data)
        tmp.flush()
        os.link(tmp.name, path)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base", required=True, type=Path, help="base directory or original test image")
    parser.add_argument("--kernel", required=True, type=Path, help="arm64 Image or Image.gz")
    parser.add_argument("--phone", required=True, type=Path, help="static AArch64 executable")
    parser.add_argument("--apks", required=True, type=Path, help="directory with the pinned APKs")
    parser.add_argument("--out", required=True, type=Path, help="new boot image (must not exist)")
    parser.add_argument("--usb", choices=USB_MODES, default="ncm")
    parser.add_argument("--manual-iram", action="store_true", help="separate PID-bound kernel only")
    parser.add_argument("--usb2-only", action="store_true", help="BL8000 high-speed comparison profile")
    parser.add_argument("--native", action="store_true",
                        help="opt-in direct display, ordinary NCM USB2 only")
    parser.add_argument("--keep-overlay", action="store_true",
                        help="diagnostic control with the LK composition left in place")
    parser.add_argument("--authorized-key", type=Path, help="one lab Ed25519 public key")
    parser.add_argument("--eea-firmware", type=Path, help="optional checked slot A backup for manual MD1")
    parser.add_argument("--vendor-img", type=Path, help="original BL8000 manufacturer files only")
    parser.add_argument("--factory-image", type=Path, help="stock raw ARM64 vendor-4.19.Image for Mali")
    args = parser.parse_args()
    try:
        data = assemble(args.base, read(args.kernel, SLOT_SIZE),
                        read(args.phone, SLOT_SIZE), args.apks, args.usb,
                        read(args.authorized_key, 8192) if args.authorized_key else None,
                        keep_overlay=args.keep_overlay, manual_iram=args.manual_iram,
                        usb2_only=args.usb2_only, vendor_img=args.vendor_img,
                        factory_image=args.factory_image, eea_firmware=args.eea_firmware, native=args.native)
        publish(args.out, data)
        print(f"{hashlib.sha256(data).hexdigest()}  {args.out}")
    except (ValueError, OSError, zlib.error, tarfile.TarError) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
