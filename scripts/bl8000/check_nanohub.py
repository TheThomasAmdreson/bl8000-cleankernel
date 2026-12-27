#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Read the BL8000 NanoHub constants and disassembly tables. No device I/O."""
import argparse
import hashlib
from pathlib import Path
import re
import struct

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("image", type=Path)
parser.add_argument("dts", type=Path)
parser.add_argument("--vendor", metavar=("HAL", "CUSTOM", "HF"), type=Path,
                    nargs=3, help="sensors.mt6877.so libsensor_custom.so libhfmanager.so")
parser.add_argument("--report", type=Path, help="original BL8000 0.5 report")
a = parser.parse_args()


def require(ok, label):
    if not ok:
        raise ValueError(label)


def checked(path, expected):
    data = path.read_bytes()
    require(hashlib.sha256(data).hexdigest() == expected, "Unexpected file: " + path.name)
    return data


image = checked(a.image, "d3e99b245c0bf891e009d77b1ff56816b5f0f5f2abb33f5432ab4df801059c35")
dt = a.dts.read_text()
base = 0xffffff8008080000


def word(addr, buf=image):
    return struct.unpack_from("<I", buf, addr)[0]


def cstring(addr, buf=image):
    return buf[addr:buf.index(b"\0", addr)].decode("ascii")


def signed(v, n):
    return (v ^ (1 << (n - 1))) - (1 << (n - 1))


def constant(*addresses, buf=image):
    value = 0
    reg = word(addresses[0], buf) & 31
    for i, addr in enumerate(addresses):
        w = word(addr, buf)
        require(w & 0x7f80001f == (0x52800000 if not i else 0x72800000) | reg,
                f"MOVZ/K at {addr:#x}")
        require(((w >> 21) & 3) == i, f"shift at {addr:#x}")
        value |= ((w >> 5) & 0xffff) << (16 * i)
    return value


def reference(adrp, add, buf=image):
    p, q = word(adrp, buf), word(add, buf)
    require(p & 0x9f000000 == 0x90000000 and q & 0xffc00000 == 0x91000000,
            f"ADRP/ADD at {adrp:#x}")
    require((p & 31) == ((q >> 5) & 31) == (q & 31), f"ADRP/ADD register at {adrp:#x}")
    imm = signed((((p >> 5) & 0x7ffff) << 2) | ((p >> 29) & 3), 21)
    return (adrp & ~0xfff) + (imm << 12) + ((q >> 10) & 0xfff)


def branch(addr, buf=image):
    w = word(addr, buf)
    require(w >> 26 == 0x25, f"BL at {addr:#x}")
    return addr + 4 * signed(w & 0x3ffffff, 26)


def cell_list(name, stride):
    rows = re.findall(r"^\s*" + name + r"\s*=\s*<([^>]+)>;", dt, re.M)
    require(len(rows) == 1, name)
    nums = [int(n, 0) for n in rows[0].split()]
    require(len(nums) % stride == 0, name + " stride")
    return [tuple(nums[k:k+stride]) for k in range(0, len(nums), stride)]


require(cell_list("legacy_table", 6) == [(11, 24, 12, 25, 34, 30)], "legacy channels")
require([x for x in cell_list("send_table", 3) if x[1] == 2] == [(11, 2, 34)], "TX")
require([x for x in cell_list("recv_table", 4) if x[1] == 2] == [(12, 2, 30, 0)], "RX")
require(cell_list("scp_mem_tbl", 2) == [(0, 0), (1, 0x4e300), (2, 0x100000),
                                       (3, 0x180000), (4, 0x19000), (7, 0x19000)],
        "SCP reserved blocks")
require(constant(0x8b8734) == constant(0x8b9fa4) == 3, "legacy control ID")
require(constant(0x8b9690) == constant(0x8b9694) == 4, "READY ID/size")
require(branch(0x8b9fb0) == branch(0x8b96a0) == 0x8ad9e4, "scp_ipi_send")
require(constant(0x8ba028) == 125, "reply timeout in stock ticks")
for action, target in ((2, 0x11d396c), (4, 0x11d396c),
                       (5, 0x11d396c), (6, 0x11d3970)):
    ptr = struct.unpack_from("<Q", image, 0x1a3e188 + (action - 2) * 8)[0] - base
    require(struct.unpack_from("<QQ", image, ptr) == (action, base + target),
            f"reply handler for {action}")
require(b"notify cmd SCP_INIT_DONE" in cstring(0x185072c).encode(), "INIT_DONE")
require(constant(0x8b61a8) == 2 and constant(0x8b637c) == 5,
        "GET_DATA and custom operation")
require(constant(0x8b69c0) == constant(0x8b65b0) == 12, "name subcommand")
require(constant(0x8b61c0) == constant(0x8b660c) == 48, "request size")
require(branch(0x8b61c4) == branch(0x8b6610) == 0x8b9b48, "synchronous control")
require(word(0x8b6928) == 0x34000176 and constant(0x8b68cc) == 9,
        "SET_CONFIG failure still falls through to identification")
require(word(0x8b73e4) == 0xb85ec289 and word(0x8b73fc) == 0xb9000729,
        "copy vendor divisor into sensor_info")
print("channel=0 legacy TX=11 RX=12 mbox=2 READY=4 control=3 bytes=48")

profiles = {
    # handle, type constant, name, vendor divisor, data case, custom case
    0: (0x8b7f24, 0x8b7f18, 0x8b7f30, (0x8b7f28,), 0x8b6218, 0x8b63d0),
    1: (0x8b7fa0, 0x8b7f9c, 0x8b7fac, (0x8b7fa4,), 0x8b6218, 0x8b6400),
    3: (0x8b7f6c, 0x8b7f68, 0x8b7f78, (0x8b7f64, 0x8b7f70), 0x8b6218, 0x8b6470),
    4: (0x8b7fd4, 0x8b7fd0, 0x8b7fdc, (0x8b7f24,), 0x8b6288, 0x8b64c4),
    7: (0x8b8004, 0x8b8000, 0x8b800c, (0x8b7f24,), 0x8b62c0, 0x8b6560),
    5: (0x8b8034, 0x8b8030, 0x8b803c, (0x8b7fa4,), 0x8b62a0, 0x8b653c),
}
ids = struct.unpack_from("<8I", image, 0x196f200)
require(ids == (1, 4, 2, 5, 8, 6, 72, 73), "sensorlist_handle_to_sensor")
for h, (load, adr, add, div, data, custom) in profiles.items():
    sid = constant(load)
    name = cstring(reference(adr, add))
    require(sid == h + 1 and sid in ids, f"wire ID for {name}")
    require(0x8b6218 + 4 * image[0x1a3dee8 + h] == data, name + " GET_DATA")
    require(0x8b63d0 + 4 * image[0x1a3def0 + h] == custom, name + " custom op")
    require(word(data) == 0xf9400be8 and word(data + 12) == 0xb9401be8,
            name + " timestamp and first signed word")
    print(f"{h} {name} hf_type={sid} hf_div={constant(*div)} data={data:#x}")
require(word(0x8b7e1c) == 0xb9401288 and word(0x8b7e20) == 0xb90017e8 and
        word(0x8b7e24) == 0xb9400e88 and word(0x8b7e28) == 0xb9001be8,
        "proximity swaps the first two words for HF")


# The one-shot path reuses exactly the same three mailbox registers that
# carry the already observed identification requests. Check outbound data,
# framing, producer/consumer cursors and notification dispatch independently.
for pc, expected in {
        0x8b683c: 0x8a8c64, 0x8b6858: 0x8a8cac, 0x8b689c: 0x8a8c1c,
        0x8b6900: 0x8b9b48, 0x8b57fc: 0x8ba21c, 0x8b5aa8: 0x8ba21c,
        0x8ba26c: 0x8bad68, 0x8baf58: 0x8ba84c, 0x8baf14: 0x8ba480,
        0x8baa18: 0x8ba480, 0x8bac28: 0x8ba480, 0x8bb714: 0x8ad8f0,
        0x8bb3d4: 0x8ad9e4, 0x8bb4d8: 0x8ad9e4,
        0x8b9358: 0x8b97a4, 0x8b9390: 0x8b97a4, 0x8b93b8: 0x8b97a4,
}.items():
    require(branch(pc) == expected, f"IPI/FIFO call at {pc:#x}")
for adrp, add, entry, target in (
        (0x8bb6fc, 0x8bb704, 0x11d852c, 0x8bb5a8),
        (0x8bb690, 0x8bb69c, 0x11db5b0, 0x8bb394),
        (0x8bb694, 0x8bb6a0, 0x11db5ac, 0x8bb444)):
    require(reference(adrp, add) == entry and word(entry) >> 26 == 5 and
            entry + signed(word(entry) & 0x3ffffff, 26) * 4 == target,
            f"CFI entry at {entry:#x}")
for pc, expected in {
        0x8b6834: 2, 0x8b6850: 2, 0x8b6898: 2, 0x8b6878: 44,
        0x8b68ac: 0x400, 0x8b68fc: 48, 0x8b574c: 0x300, 0x8b57f8: 20,
        0x8b5a04: 0x300, 0x8b5aa4: 20, 0x8ba250: 0x1091, 0x8bae3c: 0x31,
        0x8bb70c: 1, 0x8bb3c0: 1, 0x8bb4c8: 2, 0x8bb4cc: 4,
        0x8b9348: 44, 0x8b9380: 44, 0x8b93a8: 44,
}.items():
    require(constant(pc) == expected, f"NanoHub fixed field at {pc:#x}")
for pc, instruction in {
        0x8b6848: 0xb900041f, 0x8b6854: 0xb900011f, 0x8b6868: 0xd1004008,
        0x8b6884: 0xb9000968, 0x8b68b4: 0x790003e9, 0x8b68dc: 0xb90007e9,
        0x8b6914: 0x7100111f, 0x8b575c: 0xb90003ec, 0x8b5760: 0x390043eb,
        0x8b57d0: 0x390047ea, 0x8b57d4: 0xb9000fe9, 0x8b57d8: 0xf80043e8,
        0x8b59e4: 0xd2ad650c, 0x8b59e8: 0xf2c01dcc, 0x8b59ec: 0x9ad5098c,
        0x8badf4: 0x11003916, 0x8bae40: 0x39000f68, 0x8bae50: 0x39003377,
        0x8bae54: 0x2900a37c, 0x8baf0c: 0x12800002, 0x8baf1c: 0xb9000100,
        0x8ba8a4: 0x91000e78, 0x8bb4b4: 0xb90007f3, 0x8b7474: 0x7100051f,
        0x8b747c: 0x7100111f, 0x8b76d4: 0xb9400a69, 0x8b9314: 0x91004117,
        0x8b9318: 0xb9400108, 0x8b92bc: 0xb900011c, 0x8b935c: 0x9100b318,
}.items():
    require(word(pc) == instruction, f"NanoHub layout at {pc:#x}")
require(reference(0x8b571c, 0x8b5728) + 56 + 12 == reference(0x8b7f10, 0x8b7f14),
        "one-based sensor type in 56-byte descriptor")
require(reference(0x8ba480, 0x8ba488) == 0x1a3e220, "CRC table pointer")
table = struct.unpack_from("<16I", image, 0x1a3e220)
for index in range(16):
    residue = index << 28
    for _ in range(4):
        residue = (residue << 1 ^ (0x04c11db7 if residue >> 31 else 0)) & 0xffffffff
    require(residue == table[index], "NanoHub CRC table")
require(image[0x1a3df6a] == 0, "FIFO data action")
for handle, case in ((0, 0x8b7bf4), (1, 0x8b7c48), (3, 0x8b7c9c),
                     (4, 0x8b7cf0), (7, 0x8b7e08)):
    target = 0x8b78ec + 4 * struct.unpack_from("<H", image, 0x1a3dfb8 + 2 * handle)[0]
    require(target == case and word(case) & ~31 == 0xf8404280, "FIFO timestamp +4")
print("SET_CONFIG=4 block=2 FIFO +16 capacity=0xfffc8 size=44 notify=1,4")
print("IPI=1 rx=1 receipt=2 event=0x300 command=0x1091 payload=20 packet=34")
if a.report:
    require(a.report.stat().st_size < 1048576, "too large report")
    report = checked(a.report, "a43245c3f1973c54d643cf70d2aa3c7255815af30347e063b81729d4128b8a48")
    require(b"kernel=4.19.191-bl8000-0.5\n" in report and
            b"blocked=0 pending=0 sent=11 replies=10 signals=1 rejected=0 last=-61\n" in report,
            "0.5 trace")
    for h, label, raw in [(0, "accel", "icm4n607_acc"), (1, "mag", "qmc6308"),
                          (3, "gyro", "icm4n607_gyro"), (4, "light", "stk3a5x_l"),
                          (7, "proximity", "stk3a5x_p")]:
        expect = f"{label} id={h} model={raw} info=ok iio=0 sample=none ".encode()
        rows = [line for line in report.splitlines() if line.startswith(expect)]
        require(len(rows) == 1 and rows[0].endswith(b" err=-61 remote=0 iio_err=0"),
                "missing verified name or status for " + label)
        print("0.5 observed", label, raw, "remote=0 local=-61")

if a.vendor:
    hal = checked(a.vendor[0], "9df7fd17e2a2be35a38dddd4c6deee05307cb340d35becf39b412ee3b0ea3e2f")
    custom = checked(a.vendor[1], "eca9ae71a234c70e4574618bcd45f5b40be2f7473ffff861cdfd2e33f57ce442")
    hf = checked(a.vendor[2], "624403da8b21179f846e25047d391e139d09ac132c9ba64bd9789ac3edb55d02")
    require(branch(0x16aac, hal) == 0x2c110, "SensorListV1")
    require(cstring(reference(0x16458, 0x1645c, hal), hal) == "libsensor_custom.so" and
            cstring(reference(0x16470, 0x16474, hal), hal) == "getDynamicSensorList",
            "dynamic table source")
    require(branch(0x1656c, hal) == 0x2c170 and branch(0x1667c, hal) == 0x2c180,
            "HfManager::getSensorInfo then strcmp")
    require(word(0x16684, hal) == 0x9101a35a, "104-byte candidate stride")
    count = constant(0x1018, buf=custom)
    va = reference(0x101c, 0x1020, custom)
    require(count == 9 and va == 0x31d8, "getDynamicSensorList return")
    phoff = struct.unpack_from("<Q", custom, 32)[0]
    stride, n = struct.unpack_from("<HH", custom, 54)
    loads = [struct.unpack_from("<IIQQQQ", custom, phoff + k * stride) for k in range(n)]
    starts = [off + va - addr for kind, _, off, addr, _, size in loads
              if kind == 1 and addr <= va and va + count * 104 <= addr + size]
    require(starts == [0x21d8], "custom data PT_LOAD")
    for k in range(count):
        off = starts[0] + k * 104
        name, candidate, _, sid, kind = struct.unpack_from("<QQIII", custom, off)
        require(sid == kind and sid - 1 in profiles, "sensor_t type")
        print(f"candidate {sid} {cstring(name, custom)} {cstring(candidate, custom)}")
    jumps = [0x4cd4 + 4 * x for x in struct.unpack_from("<8H", hf, 0x17e6)]
    require([jumps[h] for h in profiles] == [0x5010] * 3 + [0x4ff4, 0x5164, 0x4ff4],
            "eventConvertAll data path")
    require(word(0x4c60, hf) == 0xb9402508 and word(0x501c, hf) == 0x1e211800 and
            word(0x502c, hf) == 0x1e211800 and word(0x503c, hf) == 0x1e211800 and
            word(0x5000, hf) == 0x1e211800 and word(0x5170, hf) == 0x1e211801,
            "HF divisor and scalar/vector divisions")
    print("HF vector order preserved; proximity event uses word 2. Candidates only.")
