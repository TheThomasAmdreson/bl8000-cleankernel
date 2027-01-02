#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""BL8000 bench check. No phone, network, calibration or kernel image required."""
import ast
import hashlib
import os
from pathlib import Path
import re
import shlex
import struct
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
GEN = ROOT / "drivers/net/wireless/mediatek/gen4m"
APP = ROOT / "tools/usb/bl8000/alpine"


def part(text, start, end):
    a = text.index(start)
    return text[a:text.index(end, a)]


def decl(text, start):
    return part(text, start, "\n};") + "\n};\n"


def check_n9(path):
    # Optional comparison with the same factory vendor file as the packer.
    # Verify the vendor file digest, then read the N9 extents without mounting it.
    constants = {}
    for stmt in ast.parse((APP / "stock_material.py").read_text()).body:
        if isinstance(stmt, ast.Assign) and isinstance(stmt.targets[0], ast.Name):
            key = stmt.targets[0].id
            if key in ("VENDOR_SHA", "VENDOR_BYTES", "ASSETS", "EEA_SHA", "EEA_BYTES", "EEA_ASSETS"):
                constants[key] = ast.literal_eval(stmt.value)
    with path.open("rb") as stream:
        digest = hashlib.sha256()
        for chunk in iter(lambda: stream.read(1 << 20), b""):
            digest.update(chunk)
        for prefix, name, cmd, table, code, ro in (
            ("VENDOR", "ASSETS", 0xcc344, 0xa2378, 0x8c80, 0x9b9c0),
            ("EEA", "EEA_ASSETS", 0xcfcd8, 0xa4e0c, 0x8c90, 0x9e490),
        ):
            if (path.stat().st_size, digest.hexdigest()) == (
                    constants[prefix + "_BYTES"], constants[prefix + "_SHA"]):
                break
        else:
            raise ValueError("unexpected vendor profile")
        expected, extents = constants[name]["firmware/WIFI_RAM_CODE_soc5_0_1_1.bin"]
        blob = bytearray()
        for offset, length in extents:
            if offset is None:
                blob.extend(bytes(length))
            else:
                stream.seek(offset)
                blob.extend(stream.read(length))
    if hashlib.sha256(blob).hexdigest() != expected:
        raise ValueError("N9 content mismatch")
    command, handler = struct.unpack_from("<II", blob, cmd)
    start = code + handler - 0xf04ad400
    address = 0xf05bd400 + table - ro
    if (command != 0x8a or not code <= start < ro - 144 or
            int.from_bytes(blob[start+10:start+14], "big") != (0x46200000 | (address >> 12)) or
            int.from_bytes(blob[start+14:start+18], "big") != (0x58210000 | (address & 0xfff))):
        raise ValueError("unmatched V2 command or table reference")
    source = (GEN / "nic/nic_cmd_event.c").read_text()
    pairs = [(int(a), int(b)) for a, b in re.findall(
        r"\{\s*(\d+),\s*(\d+)\s*}", part(source, "} bl_n9_v2[] = {", "\n};"))]
    if (len(pairs) != 20 or sum(8 + n for t, n in pairs) != 460 or
            [struct.unpack_from("<II", blob, table + 12*i) for i in range(20)] != pairs):
        raise ValueError("wire layout differs from pinned N9")
    print("N9 firmware table, writer reference and 20 response elements agree")


def main():
    vendor = os.environ.get("BL8000_VENDOR_IMG")
    if vendor:
        check_n9(Path(vendor))
    else:
        print("No BL8000_VENDOR_IMG, skipping firmware comparison")
    hdr = (GEN / "include/bl8000_wlan.h").read_text()
    domain = (GEN / "include/mgmt/rlm_domain.h").read_text()
    event = (GEN / "include/nic_cmd_event.h").read_text()
    fw = (GEN / "include/wsys_cmd_handler_fw.h").read_text()
    logic = (GEN / "mgmt/bl8000_n9.c").read_text()
    tables = (GEN / "mgmt/bl8000_n9_tables.h").read_text()
    binding = (GEN / "mgmt/rlm_domain.c").read_text()
    parts = {
        "TYPES": decl(hdr, "enum bl8000_wlan_stage {") +
                 decl(domain, "enum ENUM_POWER_LIMIT {") +
                 decl(domain, "enum ENUM_POWER_LIMIT_HE {") +
                 decl(domain, "enum ENUM_POWER_LIMIT_SUBBAND {") +
                 decl(domain, "struct DOMAIN_SUBBAND_INFO {") +
                 decl(domain, "struct COUNTRY_POWER_LIMIT_TABLE_DEFAULT {") +
                 decl(domain, "struct COUNTRY_POWER_LIMIT_TABLE_CONFIGURATION {") +
                 part(event, "struct CMD_SUBBAND_INFO {", "struct CMD_CHANNEL_POWER_LIMIT_V2 {") +
                 decl(fw, "struct CMD_DOMAIN_CHANNEL {") +
                 decl(fw, "struct CMD_DOMAIN_ACTIVE_CHANNEL_LIST {") + tables,
        "SELECT": part(binding, "bool bl8000_wlan_domain_bound(",
                       "uint32_t rlmDomainExtractSingleSkuInfoFromFirmware("),
        "NINE": logic[logic.index("struct bl_n9_batch {"):],
    }
    source = (HERE / "wifi-n9-model.c.in").read_text()
    for name, content in parts.items():
        marker = "/* " + name + " */"
        if source.count(marker) != 1:
            raise ValueError(name)
        source = source.replace(marker, content)
    with tempfile.TemporaryDirectory() as cwd:
        exe = Path(cwd) / "wifi-n9"
        cc = shlex.split(os.environ.get("HOSTCC", "cc"))
        subprocess.run(cc + ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                             "-Wformat=2", "-x", "c", "-", "-o", str(exe)],
                       cwd=cwd, input=source, text=True, check=True, timeout=90)
        subprocess.run([exe], cwd=cwd, check=True, timeout=15)


if __name__ == "__main__":
    main()
