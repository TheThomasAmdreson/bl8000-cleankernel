#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Static EEA MD1 checks. Read known manufacturer files only. No device I/O."""
import argparse
import csv
import hashlib
from pathlib import Path
import re
import stat
import struct
import sys
import zipfile

ROOT = Path(__file__).resolve().parents[2]
APP = ROOT / "tools/usb/bl8000/alpine"
DOC = ROOT / "Documentation/bl8000"
sys.path.insert(0, str(APP))
import eea_profile

IMAGE_SHA = "d3e99b245c0bf891e009d77b1ff56816b5f0f5f2abb33f5432ab4df801059c35"


def check(ok, topic):
    if not ok:
        raise ValueError("factory contract mismatch: " + topic)


def sha(b):
    return hashlib.sha256(b).hexdigest()


def table(name, size):
    with (DOC / name).open(encoding="utf-8", newline="") as stream:
        rows = list(csv.DictReader(stream, delimiter="\t"))
    check(len(rows) == size and all(None not in r and None not in r.values() for r in rows), name)
    return rows


def u32(data, pos):
    return struct.unpack_from("<I", data, pos)[0]


def destination(data, pos):
    word = u32(data, pos)
    check(word & 0x7c000000 == 0x14000000, "direct AArch64 branch")
    return pos + 4 * (((word & 0x3ffffff) ^ 0x2000000) - 0x2000000)


def cstring(data, pos, cap=100):
    end = data.find(b"\0", pos, pos + cap)
    check(end >= pos, "string bound")
    return data[pos:end].decode("ascii")


def stock_elf(vendor):
    # The EEA filesystem digest is checked before any documented extent
    # is consulted. Holes in the logical files remain zero-filled.
    result = {}
    with vendor.open("rb") as f:
        for row in table("eea-vendor.tsv", 15):
            n = int(row["bytes"])
            check(0 < n <= 5_000_000, "file bounds")
            data = bytearray(n)
            end = 0
            for extent in row["logical_block:source_block:blocks"].split(","):
                logical, disk, blocks = [int(x) * 4096 for x in extent.split(":")]
                length = min(blocks, n - logical)
                check(end <= logical < n and 0 < disk <= eea_profile.EEA_BYTES - length
                      and length > 0, "extent bounds")
                f.seek(disk)
                end = logical + length
                data[logical:end] = f.read(length)
            label = row["vendor_file"]
            check(label not in result and len(data) == n and sha(data) == row["sha256"], label)
            result[label] = bytes(data)
    return result


def component(backup, name, count):
    # The archive was just checked in eea_profile.verify. Take only the
    # pinned prefix needed for this comparison. No extraction to disk.
    if backup.is_dir():
        with (backup / name).open("rb") as fd:
            return fd.read(count)
    with zipfile.ZipFile(backup) as z:
        item, = (i for i in z.infolist() if i.filename in (name, "firmware/" + name))
        with z.open(item) as fd:
            return fd.read(count)


def kernel(image):
    check(stat.S_ISREG(image.lstat().st_mode) and image.stat().st_size == 32860160,
          "stock Image length")
    data = image.read_bytes()
    check(sha(data) == IMAGE_SHA, "stock Image digest")
    for i, port in enumerate(table("md1-ports.tsv", 86)):
        at = 0x1dd5a20 + i * 0x120
        check(at == int(port["image_offset"], 0) and i == int(port["index"]), "port offset")
        params = struct.unpack_from("<IIBBBBBxH", data, at)
        expected = tuple(int(port[k], 0) for k in (
            "tx_ch", "rx_ch", "txq", "rxq", "txq_exp", "rxq_exp", "hif", "flags"))
        check(params == expected, f"port {i} directions/queues/HIF")
        ops, minor, name = struct.unpack_from("<QI4xQ", data, at + 16)
        base = 0xffffff8008080000
        check(ops - base == int(port["ops_offset"], 0) and name - base == int(port["name_offset"], 0)
              and minor == int(port["minor"]) and cstring(data, name - base) == port["name"],
              f"port {i} binding")
    check(u32(data, 0x8c9d7c) == 0xb9400689 and u32(data, 0x8c9d80) == 0xb900e909 and
          u32(data, 0x8cb448) == 0xb940ea68, "boot word 1 and HS1 SBP")
    check([u32(data, p) for p in (0x922c0c, 0x922c14, 0x922c18, 0x922c1c)] ==
          [0x5280a0a0, 0x72b84000, 0x528000c1, 0xaa1f03e2], "BOOT_UP call")
    print("Image: 86 MD1 ports, boot word and BOOT_UP call")


def boot(backup):
    lk = component(backup, "lk_a.img", 0xc0000)
    check(cstring(lk, 0xb1dc0) == "androidboot.slot_suffix=%s androidboot.slot=%s", "LK slots")
    atf = component(backup, "tee_a.img", 0x38200)[0x200:]
    check(sha(atf) == "79294212763d2fe3dd6e01b1559b098c571fd25b4e815c7ade8239bd9ced6492",
          "ATF block")
    check([destination(atf, n) for n in (0xe034, 0x16168, 0x16f5c)] ==
          [0x16100, 0x16f14, 0x16d64], "ATF dispatch")
    for table_va, base, index, target in ((0x2f9d8, 0x1614c, 6, 0x16168),
                                           (0x2fbe4, 0x16f5c, 0, 0x16f5c)):
        check(base + 4 * struct.unpack_from("b", atf, table_va + index)[0] == target,
              "BOOT_UP selector")
    check(u32(atf, 0x16d6c) == 0x52800021 and u32(atf, 0x16d74) == 0xb9000001 and
          atf[0x16d68:0x16d6c] == atf[0x16da8:0x16dac] and
          atf[0x16d70:0x16d74] == atf[0x16dac:0x16db0] and
          u32(atf, 0x16db0) == 0xb9400000 and u32(atf, 0x16dbc) == 0xd65f03c0, "release readback")
    check([u32(atf, p) for p in (0xcaf4, 0xcb50, 0xcb60)] ==
          [0x38276860, 0x12005c42, 0xb9000062], "separate lock and APC store")
    md = component(backup, "md1img_a.img", 0x2003020)
    offset = u32(md, 4)
    check(offset == 0x2002e20 and cstring(md, offset + 104) == "MOLY.NR15.R3.MP.V155.P4"
          and md[offset:offset + 12] == b"CHECK_HEADER", "V155.P4 header")
    names = (ROOT / "include/uapi/linux/bl8000-nvdata.h").read_text()
    entries = re.findall(r'X\(\s*(\d+), "([A-Z0-9_]+)", (0x[0-9a-f]+)\)', names)
    check(len(entries) == 156, "calibration entries")
    for i, (idx, name, old) in enumerate(entries):
        check(i == int(idx) and cstring(md, int(old, 16) + 0x8018) == "Z:\\NVRAM\\CALIBRAT\\" + name,
              "V155.P4 calibration literal")
    for pos, what in ((0x18aeb90, b"+EAIC: "), (0x18ade64, b"+EMULTIIMS: "),
                      (0x194d388, b"+CIREGU: "), (0x195f490, b"+CIREG: "),
                      (0x1943e98, b"+EIMSPDN: "), (0x194c98c, b"+CUSD: ")):
        check(md.startswith(what, pos), "MD1 event family")
    check(cstring(md, 0x19601cc) == "+ES3G:" and cstring(md, 0x1b849b0) == "+ES3G",
          "main protocol query")
    for off, count in ((0x194a634, 13), (0x194a664, 10), (0x194a6e4, 10),
                       (0x194cd9c, 10), (0x194cdc4, 13)):
        fmt = cstring(md, off)
        check(fmt.startswith("+ECSQ: ") and len(re.findall("%[ud]", fmt)) == count,
              "MD1 ECSQ fields")
    print("Slot A: LK marker, ATF dispatch/readback, EMI stores, V155.P4, 156 calibration names, events")


def radio(assets):
    ril = assets["lib64/libmtk-ril.so"]
    mux = assets["bin/gsm0710muxd"]
    cfg = assets["lib64/libcustom_nvram.so"]
    check(cfg[0xd818 + 0x46:0xd818 + 0x49] == b"001" and
          cstring(cfg, 0xd818) == "/mnt/vendor/nvdata/APCFG/APRDCL/MD_SBP" and
          struct.unpack_from("<III", cfg, 0xd818 + 0x4c) == (24, 1, 1),
          "MD_SBP v001 descriptor")
    check(cstring(assets["bin/ccci_mdinit"], 0x604f) == "/mnt/vendor/nvdata/APCFG/APRDCL/CXP_SBP",
          "CXP_SBP name")
    # Checked ELF segments: the .text/.rodata VAs in this RIL have
    # offset zero. In gsm0710muxd .data.rel.ro has delta 0x2000.
    ports = {}
    for i in range(1, 25):
        dlci, n1, name = struct.unpack_from("<III", mux, 0x12050 - 0x2000 + 12 * i)
        check(n1 == 512 and 0 < dlci < 64, "mux N1")
        ports[cstring(mux, name)] = dlci
    routes = []
    for i in range(11):
        routes.append([ports[cstring(ril, 0x151a70 + 32 * (i + j * 12))] for j in (0, 1)])
    src = (APP / "mobile/bl_radio.c").read_text()
    mapped = [(int(a), int(b), int(c)) for a, b, c in
              re.findall(r'\[(\d+)\] = \{ (\d+), (\d+) \}', src)]
    check(mapped == [(i, *pair) for i, pair in enumerate(routes)], "11 DSDS routes")
    for row in table("eea-channel.tsv", 16):
        cid = int(row["c_id"])
        instruction = u32(ril, int(row["mov_va"], 0))
        check(instruction == (0x52800001 | cid << 5 if cid else 0x2a1f03e1),
              "RIL c_id assignment")
        check(destination(ril, int(row["register_va"], 0)) == int(row["target_va"], 0) == 0x463f10,
              "RIL handler registration")
    modes = table("eea-erats.tsv", 34)
    for i, row in enumerate(modes):
        v = int(row["table_byte_va"], 0)
        check(int(row["android"]) == i and v == 0x15d2cb + i and
              0x32c0b4 + 4 * ril[v] == int(row["branch_va"], 0), "ERAT jump")
    values = re.search(r'unsigned char modes\[\] = \{([^}]+)\}', src).group(1)
    check([int(x) for x in re.findall(r'\d+', values)] == [int(r["erat"]) for r in modes],
          "ERAT source")
    check([0x22133c + 4 * b for b in ril[0x155f94:0x155f9a]] ==
          [0x2213c8, 0x22133c, 0x221358, 0x221360, 0x22134c, 0x2213bc], "IMS call mode table")
    # Primary protocol, requested before slot-specific initialization
    # by both the radio and capability switch handlers.
    check(cstring(ril, 0x129b0b) == "AT+ES3G?" and cstring(ril, 0x10ab54) == "+ES3G:",
          "RIL ES3G command")
    check([destination(ril, p) for p in (0x313c24, 0x31a824, 0x3143e0, 0x314418, 0x31aa74)]
          == [0x464ce0, 0x464f60, 0x463fe0, 0x45d870, 0x45d870], "RIL main SIM dispatch")
    for start in (0x314428, 0x31aa84):
        check([u32(ril, start + i) for i in (0, 8, 16)] ==
              [0x7100087f, 0x7100207f, 0x7100107f], "RIL main SIM masks")
    # Multiline query, the same signal update handler for solicited
    # and unsolicited rows, ten fields followed by three more for NR.
    check(cstring(ril, 0x11d0b8) == "AT+ECSQ" and
          [destination(ril, pos) for pos in (0x32e6e8, 0x32e880, 0x31f860, 0x345ac0)] ==
          [0x464190, 0x465470, 0x465470, 0x466120], "RIL ECSQ dispatch")
    reads = [0x345894 + i * 24 for i in range(10)] + [0x345990 + i * 24 for i in range(3)]
    check(all(destination(ril, pos) == 0x45d870 for pos in reads) and
          u32(ril, 0x345980) == u32(ril, 0x345b3c) == 0x7140211f, "RIL NR layout")
    check([struct.unpack_from("<ii", ril, p) for p in (0x151898, 0x151a40, 0x151978, 0x151830)]
          == [(-173, -9), (-560, -80), (44, 3), (140, 20)], "RIL LTE power limits")
    check(cstring(ril, 0x15028e, 768).endswith(
          "ssRsrp: %d, ssRsrq: %d, ssSinr: %d, csiRsrp: %d, csiRsrq: %d, csiSinr: %d"),
          "RIL NR output order")
    print("Vendor: 15 hashes, SBP, 11 DSDS pairs, 16 registrations, 34 ERAT, 6 IMS branches, LTE/NR ECSQ, ES3G")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for option in ("firmware", "vendor", "image"):
        parser.add_argument("--" + option, type=Path, required=True)
    args = parser.parse_args()
    try:
        eea_profile.verify(args.firmware, args.vendor)
        kernel(args.image)
        boot(args.firmware)
        radio(stock_elf(args.vendor))
    except (OSError, KeyError, IndexError, ValueError, struct.error, zipfile.BadZipFile) as exc:
        parser.error(str(exc))
    print("Static comparisons passed. No evidence of live boot, lock state, radio registration or writes.")


if __name__ == "__main__":
    main()
