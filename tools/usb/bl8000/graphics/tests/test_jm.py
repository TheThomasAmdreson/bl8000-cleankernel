#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline LP64 Linux test of bl_jm.c. No devices or Mesa build required."""
from pathlib import Path
import hashlib
import os
import shlex
import struct
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
GRAPHICS = HERE.parent
ROOT = GRAPHICS.parents[3]
UAPI = ROOT / "drivers/gpu/mediatek/bl8000/jm/include/uapi/gpu/arm/midgard"


def factory_image(path):
    """Pin instructions and direct calls in the BL8000 factory ARM64 Image."""
    if not path.is_file() or path.stat().st_size != 32860160:
        raise ValueError("Expected uncompressed stock Image")
    raw = path.read_bytes()
    if hashlib.sha256(raw).hexdigest() != "d3e99b245c0bf891e009d77b1ff56816b5f0f5f2abb33f5432ab4df801059c35":
        raise ValueError("Different stock kernel")
    insns = {
        0x7c09bc: 0xb27302c8,  # ORR 0x2000, BASE_MEM_SAME_VA
        0x7b8124: 0x37680368,  # kbase_mem_alloc tests bit 13
        0x7b861c: 0x52800801,  # 64 cookies
        0x7b8684: 0x91410108,  # page offset + 0x40000
        0x7a86b8: 0x36300094,  # BASE_MEM_GPU_VA_SAME_4GB_PAGE bit 6
        0x7a86c0: 0xb2780108,  # becomes region flag 0x100
        0x7ecd14: 0xd3482115,  # get_unmapped_area extracts bit 8
        0x7a7ee8: 0x39406022,  # sync type from offset 24
        0x7a7eec: 0x7100085f,  # CSYNC = 2
        0x7a7ef4: 0x7100045f,  # MSYNC = 1
        0x7a7f14: 0x2a1f03e2,  # CSYNC -> 0, MSYNC stays 1
        0x7cd8f0: 0x53037d4d,  # JS features >> 3
        0x7cd8f4: 0x53057d4e,  # JS features >> 5
        0x7cd8fc: 0x121f01ab,  # bit 4 -> REQ_CS
        0x7cd900: 0x121e01cd,  # bit 7 -> REQ_T
        0x7cd90c: 0x3309254b,  # bit 9 -> REQ_FS
        0x7d052c: 0x528080c9,  # FS excludes mask 0x406
    }
    calls = {
        0x7c09d8: 0x7b8000,  # MEM_ALLOC
        0x7b80a4: 0x7a9560,  # check_alloc_flags
        0x7ecdbc: 0x7ece88,  # unmapped_area_topdown
        0x7bb93c: 0x7a72b0,  # gpu_mmap
        0x7c0024: 0x7a7eb4,  # MEM_SYNC
        0x7a7f18: 0x7a7f24,  # do_syncset
        0x7a817c: 0x7a7c40,  # sync_single
        0x7c0690: 0x7ba084,  # MEM_IMPORT
        0x7be7b0: 0x7cbb70,  # JOB_SUBMIT
        0x7cc604: 0x7d0524,  # js_is_atom_valid
        0x7cc858: 0x7ab470,  # map_external_resource
        0x7b68b4: 0x7c8464,  # sync_fence_out_create
        0x7c8478: 0x7d5178,  # fence_out_new
        0x7c8480: 0xb8bdac,  # sync_file_create
        0x7c84a4: 0x3b2ac4,  # fd_install
    }
    for site, expected in insns.items():
        if struct.unpack_from("<I", raw, site)[0] != expected:
            raise ValueError(f"Unexpected instruction at Image+{site:x}")
    for site, target in calls.items():
        word, = struct.unpack_from("<I", raw, site)
        signed = ((word & 0x3ffffff) ^ 0x2000000) - 0x2000000
        if word >> 26 != 0x25 or site + signed * 4 != target:
            raise ValueError(f"Unexpected branch at Image+{site:x}")
    if not raw.startswith(b"mali\0mali.timeline\0", 0x1a15b80):
        raise ValueError("Unexpected sync_file labels")
    print(f"JM factory Image OK: {len(insns)} instructions, {len(calls)} calls, timeline labels")


def main():
    if os.environ.get("BL8000_FACTORY_IMAGE"):
        factory_image(Path(os.environ["BL8000_FACTORY_IMAGE"]))
    cc = shlex.split(os.environ.get("HOSTCC", "cc"))
    if not cc:
        raise ValueError("Missing host C compiler")
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "jm-model"
        cmd = cc + [
            "-std=gnu11", "-UNDEBUG", "-O2", "-Wall", "-Wextra", "-Wformat=2", "-Werror",
            "-I", str(GRAPHICS / "mesa"), "-I", str(GRAPHICS.parent / "alpine"),
            "-I", str(UAPI), "-x", "c", str(HERE / "jm-model.c.in"), "-o", str(exe),
        ]
        subprocess.run(cmd, check=True)
        summary = subprocess.check_output([exe], text=True, timeout=20)
        if summary != "JM 11.38 mock OK: 75 cases, SAME_VA, UMM, MSYNC, CSYNC, atoms, sync_file\n":
            raise ValueError("Incomplete JM model")
        print(summary, end="")


if __name__ == "__main__":
    main()
