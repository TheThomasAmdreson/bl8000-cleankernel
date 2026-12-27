#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Read-only, offline checks for the one BL8000 CTPM_FW_DEF in vendor.Image.

No firmware extraction, transfer, GPIO or device access. Passing these checks
does not identify the physical touch controller or authorize loading code.
"""
import argparse
import hashlib
import json
from pathlib import Path
import stat
import struct
import sys

IMAGE_SHA = 'd3e99b245c0bf891e009d77b1ff56816b5f0f5f2abb33f5432ab4df801059c35'
DEF_SHA = '834ac5aeb35be895ac0551bd4825d3c26a547aa04629227f79a7dc8941e205ce'
START = 0x1e224b8
SIZE = 0x2d100
HEADER = 0x100
# Name, fbi mode, file start/end inclusive, nominal IRAM address, block CRC.
BLOCKS = [
    ('AP',      1, 0x00000, 0x13fff, 0x00000, 0x2aee7bf0),
    ('DATA',    1, 0x28000, 0x29fff, 0x20200, 0x18b40069),
    ('TUNING',  1, 0x2a000, 0x2a1ff, 0x20000, 0x01c8a21a),
    ('GESTURE', 4, 0x2b000, 0x2cfff, 0x11f00, 0xa0176926),
    ('MP',      5, 0x14000, 0x27fff, 0x00000, 0x901ed8e7),
]
NAMES = (0x17987a6, 0x16cd24e, 0x186ab28, 0x1917715, 0x17ac0d2)


def need(ok, msg):
    if not ok:
        raise ValueError(msg)


def be(b):
    return int.from_bytes(b, 'big')


def check_image(image):
    need(hashlib.sha256(image).hexdigest() == IMAGE_SHA, 'wrong uncompressed factory Image')
    for off, target in [(0xc8bc8c, 0xc89bf8), (0xc8bccc, 0xc9037c),
                        (0xc8bcec, 0xc95684), (0xc8bd14, 0xc952dc),
                        (0xc9533c, 0xc8fdf8), (0xcac58c, 0xcacd14)]:
        ins = struct.unpack_from('<I', image, off)[0]
        disp = ((ins & 0x3ffffff) ^ 0x2000000) - 0x2000000
        need(ins >> 26 == 0x25 and off + 4 * disp == target, f'BL at {off:#x}')

    def word(o):
        return struct.unpack_from('<I', image, o)[0]

    # ADRP X10 + ADD X10, X10, #... and MOV/MOVK W11.
    ins = word(0xc8bd68)
    need(ins & 0x9f00001f == 0x9000000a, 'DEF adrp')
    pages = ((ins >> 29) & 3) | (((ins >> 5) & 0x7ffff) << 2)
    imm = word(0xc8bd8c)
    need(imm & 0xffc003ff == 0x9100014a, 'DEF add')
    need(0xc8b000 + pages * 4096 + ((imm >> 10) & 4095) == START, 'DEF offset')
    lo, hi = word(0xc8bd6c), word(0xc8bd90)
    need(lo & 0xffe0001f == 0x5280000b and hi & 0xffe0001f == 0x72a0000b, 'DEF size ops')
    need(((lo >> 5) & 65535) + (((hi >> 5) & 65535) << 16) == SIZE, 'DEF size')
    for off, (name, *_) in zip(NAMES, BLOCKS):
        need(image.startswith(name.encode() + b'\0', off), 'fbi name ' + name)
    need(image.startswith(b'DEF\0', 0x17e437c), 'default module tag')
    need(image.startswith(b'ILITEK_FW\0', 0x17d1377), 'external firmware name')
    return image[START:START + SIZE]


def crc(data):
    # Image +cacd30/+cacd4c, +cacdc8..+cace5c. No reflection or final XOR.
    c = 0xffffffff
    for octet in data:
        c ^= octet << 24
        for _ in range(8):
            c = ((c << 1) ^ (0x04c11db7 if c >> 31 else 0)) & 0xffffffff
    return c


def inspect(blob):
    need(len(blob) == SIZE, 'DEF length')
    h, data = blob[:HEADER], blob[HEADER:]
    need(h[0x16:0x1a] != b'\xff' * 4, 'different header branch')
    mask, count = be(h[0x81:0x83]), h[0x83]
    need((mask, count) == (0x1f, 5), 'bitmap/count')
    # +cac408..+cac440. Read 17 four-byte records, ignoring zero IDs.
    fixed = {}
    for off in range(4, 4 + 17 * 4, 4):
        dest, ident = be(h[off:off+3]), h[off+3]
        if ident:
            need(ident in (2, 3) and ident not in fixed and dest, 'override ID')
            fixed[ident] = dest
    need(fixed == {2: 0x20200, 3: 0x20000}, 'override map')

    result, ranges, destinations = [], [], []
    for ident, (name, mode, start, end, target, want_crc) in enumerate(BLOCKS, 1):
        off = 0x84 + 6 * (ident - 1)
        lo, hi = be(h[off:off+3]), be(h[off+3:off+6])
        need(0 <= lo < hi < len(data) and hi - lo >= 4, 'bounds ' + name)
        need((lo, hi) == (start, end), 'unexpected range ' + name)
        chunk = data[lo:hi+1]
        stored = be(chunk[-4:])
        need(crc(chunk[:-4]) == stored == want_crc, 'CRC ' + name)
        ranges.append((lo, hi + 1))
        if mode == 1:
            address = fixed.get(ident, 0)
            need(address == target, 'run address ' + name)
            destinations.append((address, address + len(chunk)))
        result.append(dict(id=ident, name=name, fbi_mode=mode, start=hex(lo),
                           end_inclusive=hex(hi), bytes=len(chunk),
                           crc=f'{stored:08x}', iram_start=hex(target)))
    for spans in (ranges, destinations):
        spans.sort()
        need(all(a[1] <= b[0] for a, b in zip(spans, spans[1:])), 'overlapping ranges')
    need(data[0x2a200:0x2b000] == b'\xff' * 0xe00, 'unexpected content in gap')
    need(sum(r['bytes'] for r in result if r['fbi_mode'] == 1) == 0x16200, 'run total')
    ap_end, mp_end = BLOCKS[0][3], BLOCKS[4][3]
    gesture = struct.unpack_from('<4I', data, ap_end - 0x37)
    need(gesture == (0x11f00, 0x13b18, 0x2b000, 0x2c8be), 'gesture override')
    result[3]['revised_runtime_bytes'] = gesture[3] - gesture[2]
    off = ap_end - 0x4f
    meta = data[off:off+0x4b]
    need(meta[:4] == bytes.fromhex('eaf8ffff') and meta[0] & 2, 'report flags')
    need(struct.unpack_from('<4H', meta, 4) == (0, 0, 2047, 2047), 'axis bounds')
    need(struct.unpack_from('<2H', meta, 16) == (1080, 2460), 'panel dimensions')
    fw, core = be(meta[0x30:0x34]), be(meta[0x44:0x48])
    mp = be(data[mp_end-0x1f:mp_end-0x1b])
    need((fw, core, mp) == (0x04a00401, 0x02000100, 0x04a00100), 'versions')
    need(hashlib.sha256(blob).hexdigest() == DEF_SHA, 'DEF digest')
    return dict(image_sha256=IMAGE_SHA, def_sha256=DEF_SHA, blob_size=len(blob),
                header_bytes=HEADER, fbi=result, mode_1_bytes=0x16200,
                ap_info_image=hex(START+HEADER+off), firmware=f'{fw:08x}',
                core=f'{core:08x}', mp=f'{mp:08x}', host_download=True,
                normalized_axis_max=[2047, 2047], display=[1080, 2460],
                supported_pid=None, hardware_tested=False)


def test(blob):
    # Negative cases are in-memory mutations only.
    need(crc(b'123456789') == 0x0376e6e7, 'CRC fixture')
    checks = [
        (0x81, 'bitmap/count'), (0x83, 'bitmap/count'), (0x07, 'override ID'),
        (0x05, 'override map'), (0x8a, 'bounds DATA'), (0x85, 'unexpected range AP'),
        (HEADER+0x2a200, 'unexpected content in gap'), (0, 'DEF digest'),
    ]
    for name, _, lo, hi, _, _ in BLOCKS:
        checks.extend([(HEADER+lo, 'CRC '+name), (HEADER+hi, 'CRC '+name)])
    for off, expected in checks:
        tmp = bytearray(blob)
        tmp[off] ^= 0x80
        try:
            inspect(tmp)
        except ValueError as exc:
            need(str(exc) == expected, f'{off:#x}: {exc}, expected {expected}')
        else:
            raise ValueError(f'negative case accepted at {off:#x}')
    return len(checks)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('image', type=Path)
    cli.add_argument('--selftest', action='store_true')
    args = cli.parse_args()
    st = args.image.stat()
    need(stat.S_ISREG(st.st_mode) and START+SIZE <= st.st_size <= 256*1024*1024,
         'need a regular, uncompressed Image file')
    blob = check_image(args.image.read_bytes())
    summary = inspect(blob)
    if args.selftest:
        summary['negative_cases'] = test(blob)
    print(json.dumps(summary, indent=2))


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, struct.error) as error:
        sys.exit(f'error: {error}')
