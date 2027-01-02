# SPDX-License-Identifier: GPL-2.0-only
"""Offline receipt for explicitly selected BL8000 EEA V09 firmware.

Only inspect slot A firmware components. No extraction, device I/O, loading
of executable code, signing, or comparison with a live security monitor.
"""
import argparse
import hashlib
from pathlib import Path
import stat
import zipfile
import zlib

from stock_material import EEA_BYTES, EEA_SHA

MARK = b" bl8000.md1fw=eea-a-v09"
A_FILES = {
    "lk_a.img": (2097152, "dedaa4eb4057930e494572cde3dc46a7b1e72931bf06ec502f4911804c30e1bc"),
    "tee_a.img": (5242880, "ded612b94f15a0bf2ed14df8b094a6982bef26aa26b530bad7bfbdcd6df845ec"),
    "md1img_a.img": (209715200, "eacd702291d5644d4c931a6a2ddd72225404c5df5b57e78354eda775c961d20f"),
}


def digest(stream, size, expected, label):
    sha = hashlib.sha256()
    remain = size
    while remain:
        chunk = stream.read(min(1024 * 1024, remain))
        if not chunk:
            break
        remain -= len(chunk)
        sha.update(chunk)
    if remain or stream.read(1) or sha.hexdigest() != expected:
        raise ValueError(f"BL8000 EEA V09: incorrect size or SHA-256 for {label}")


def regular(path, limit):
    info = path.lstat()
    if not stat.S_ISREG(info.st_mode) or info.st_size > limit:
        raise ValueError("expected a regular EEA firmware input")
    return info.st_size


def verify(backup, vendor):
    if backup is None:
        return b""
    if vendor is None or regular(vendor, EEA_BYTES) != EEA_BYTES:
        raise ValueError("the manual EEA profile requires BL8000 EEA V09 vendor.img")
    with vendor.open("rb") as f:
        digest(f, EEA_BYTES, EEA_SHA, "vendor.img")
    if backup.is_dir() and not backup.is_symlink():
        for label, (size, sha) in A_FILES.items():
            p = backup / label
            if regular(p, size) != size:
                raise ValueError(f"incorrect size for {label}")
            with p.open("rb") as f:
                digest(f, size, sha, label)
    else:
        regular(backup, 2**30)
        try:
            with zipfile.ZipFile(backup) as z:
                for label, (size, sha) in A_FILES.items():
                    items = [i for i in z.infolist() if i.filename in (label, "firmware/" + label)]
                    if (len(items) != 1 or items[0].file_size != size or
                            items[0].flag_bits & 1 or items[0].compress_type not in
                            (zipfile.ZIP_STORED, zipfile.ZIP_DEFLATED)):
                        raise ValueError(f"expected one exact EEA slot A member for {label}")
                    with z.open(items[0]) as f:
                        digest(f, size, sha, label)
        except (zipfile.BadZipFile, RuntimeError, EOFError, zlib.error) as exc:
            raise ValueError("malformed EEA firmware archive") from exc
    return MARK


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("firmware", type=Path)
    parser.add_argument("vendor", type=Path)
    args = parser.parse_args()
    try:
        verify(args.firmware, args.vendor)
    except (ValueError, OSError) as error:
        parser.error(str(error))
    print("EEA V09 slot A LK, TEE/BL31, MD1 and vendor verified offline. Live boot not attested.")
