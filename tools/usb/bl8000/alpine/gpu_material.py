# SPDX-License-Identifier: GPL-2.0-only
"""Read only the BL8000 Mali r1p0 erratum payload from the pinned stock Image."""
import hashlib
import os
import stat
import struct

IMAGE_SIZE = 32860160
IMAGE_SHA = "d3e99b245c0bf891e009d77b1ff56816b5f0f5f2abb33f5432ab4df801059c35"
VIRTUAL = 0xffffff8008080000
ENTRY = 0x1b1a200
NAME = 0x16c9c00
DATA = 0x1202200
SIZE = 440
DIGEST = "1a52a7f3c7c8b15e13e226d0956091621a83baafd80a3f93debb8271110e5951"
BASENAME = "valhall-1691526.wa"
PATH = "lib/firmware/" + BASENAME


def payload(path):
    if path is None:
        return None
    fd = os.open(path, os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW | os.O_NONBLOCK)
    with os.fdopen(fd, "rb") as source:
        st = os.fstat(fd)
        if not stat.S_ISREG(st.st_mode) or st.st_size != IMAGE_SIZE:
            raise ValueError("expected the stock BL8000 uncompressed vendor-4.19.Image")
        image = source.read(IMAGE_SIZE + 1)
    if len(image) != IMAGE_SIZE or hashlib.sha256(image).hexdigest() != IMAGE_SHA:
        raise ValueError("unexpected factory kernel Image")
    # The sole entry between __start_builtin_fw and __end_builtin_fw.
    if (struct.unpack_from("<QQQ", image, ENTRY) != (VIRTUAL + NAME, VIRTUAL + DATA, SIZE)
            or not image.startswith(BASENAME.encode("ascii") + b"\0", NAME)):
        raise ValueError("wrong built-in firmware entry")
    data = image[DATA:DATA + SIZE]
    if (hashlib.sha256(data).hexdigest() != DIGEST
            or struct.unpack_from("<HHI", data) != (0x4157, 2, 416)
            or struct.unpack_from("<IIQ", data, 424) != (0, 392, 6)
            or struct.unpack_from("<IIII", data, 400) != (384, 6, 8, 0)):
        raise ValueError("unexpected BL8000 Mali firmware layout")
    return data


def verify(nodes, path):
    expected = payload(path)
    matches = {p for p in nodes if p.rsplit("/", 1)[-1] == BASENAME}
    if matches != ({PATH} if expected is not None else set()):
        raise ValueError("unexpected or missing Mali WA, check --factory-image")
    if not matches:
        return
    for name in ("lib", "lib/firmware"):
        p = nodes.get(name)
        if not p or not stat.S_ISDIR(p.mode) or p.uid or p.gid or p.mode & 0o022:
            raise ValueError(f"unsafe firmware parent {name}")
    n = nodes[PATH]
    if n.mode != 0o100600 or n.uid or n.gid or n.links != 1 or n.data != expected:
        raise ValueError("wrong Mali WA or file mode")
