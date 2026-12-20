#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Static checks of selected ARM64 branches, setup constants and transfer sizes.

Consumes the pinned BL8000 Image and stock.config. Never executes Image or
the touch firmware. No device I/O, SPI access or outbound command encoding.
"""
from pathlib import Path
import argparse
import json
import stat
import struct
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from verify_ctpm import check_image, inspect, need


def signed(v, n):
    return (v ^ (1 << (n - 1))) - (1 << (n - 1))


class StaticImage:
    def __init__(self, data):
        self.data = data
        self.links = 0

    def w(self, off):
        return struct.unpack_from('<I', self.data, off)[0]

    def target(self, off, dest, kind='bl'):
        op = self.w(off)
        if kind in ('bl', 'b'):
            need(op >> 26 == (37 if kind == 'bl' else 5), f'{off:#x} {kind}')
            disp = signed(op & 0x3ffffff, 26)
        elif kind in ('cbz', 'cbnz'):
            need((op >> 24) & 127 == 52 + (kind == 'cbnz'), f'{off:#x} {kind}')
            disp = signed(op >> 5 & 0x7ffff, 19)
        elif kind in ('tbz', 'tbnz'):
            need((op >> 24) & 127 == 54 + (kind == 'tbnz'), f'{off:#x} {kind}')
            disp = signed(op >> 5 & 0x3fff, 14)
        else:
            need(op & 0xff00001f == 0x54000000 | int(kind), f'{off:#x} B.cond')
            disp = signed(op >> 5 & 0x7ffff, 19)
        need(off + disp * 4 == dest, f'{off:#x} -> {off + disp * 4:#x} != {dest:#x}')
        self.links += 1

    def calls(self, first, end, function):
        found = []
        for off in range(first, end, 4):
            w = self.w(off)
            if w >> 26 == 37 and off + 4 * signed(w & 0x3ffffff, 26) == function:
                found.append(off)
        return found

    def field(self, off, kind, reg, base, displacement):
        template, scale = {
            'lw': (0xb9400000, 4), 'sw': (0xb9000000, 4),
            'lx': (0xf9400000, 8), 'sx': (0xf9000000, 8),
            'lb': (0x39400000, 1), 'sb': (0x39000000, 1),
        }[kind]
        need(displacement % scale == 0, 'unaligned field')
        expected = template | ((displacement // scale) << 10) | (base << 5) | reg
        need(self.w(off) == expected, f'{off:#x} {kind} object+{displacement:#x}')

    def cfi(self, adrp, add, reg, expected):
        a = self.w(adrp)
        i = self.w(add)
        need(a & 0x9f00001f == 0x90000000 | reg, 'ADRP')
        need(i & 0xffc003ff == 0x91000000 | (reg << 5) | reg, 'ADD')
        pages = ((a >> 5 & 0x7ffff) << 2) | ((a >> 29) & 3)
        target = (adrp & ~4095) + (signed(pages, 21) << 12) + (i >> 10 & 4095)
        self.target(target, expected, 'b')
        return hex(target)

    def decode(self, off, r):
        # Only the small integer expressions used immediately before the BLs.
        # The offsets and the chosen non-cascade path are manually specified.
        op = self.w(off)
        dst, src = op & 31, (op >> 5) & 31
        nbits = 64 if op >> 31 else 32
        mask = (1 << nbits) - 1
        if op & 0x7f800000 in (0x52800000, 0x72800000, 0x12800000):
            val = (op >> 5) & 65535
            shift = 16 * (op >> 21 & 3)
            need(shift < nbits, 'invalid wide immediate')
            if op & 0x7f800000 == 0x72800000:
                val = (r[dst] & ~(65535 << shift)) | (val << shift)
            elif op & 0x7f800000 == 0x12800000:
                val = ~(val << shift)
            else:
                val <<= shift
        elif op & 0x7fe0ffe0 == 0x2a0003e0:
            val = r[op >> 16 & 31]
        elif op & 0x7fc00000 in (0x11000000, 0x51000000):
            imm = op >> 10 & 4095
            val = r[src] + (-imm if op & 0x40000000 else imm)
        elif op & 0xffc00000 == 0x32000000:
            # 32-bit ORR with logical immediate, single 32-bit element.
            count, rot = (op >> 10 & 63) + 1, (op >> 16 & 31)
            need(count < 32, 'unsupported bit mask')
            bits = (1 << count) - 1
            val = r[src] | (bits >> rot) | (bits << (32 - rot))
        elif op & 0xffc003ff == 0xb9400261:
            val = f'saved[{op >> 10 & 4095}]'
        else:
            raise ValueError(f'not a supported setup instruction: {off:#x} {op:08x}')
        r[dst] = (val & mask) if isinstance(val, int) else val

    def number(self, reg, *offsets):
        r = {31: 0}
        for pc in offsets:
            self.decode(pc, r)
        return r[reg]

    def io(self, spans, fn, registers):
        r = {31: 0, **registers}
        calls = []
        for first, last in spans:
            for pc in range(first, last, 4):
                self.decode(pc, r)
            self.target(last, fn)
            calls.append((r[0], r[1], r[2]))
            for i in range(19):
                r.pop(i, None)
        return calls


def verify(image, config):
    report = inspect(check_image(image))
    a = StaticImage(image)
    read, write, delay = 0xc8fdf8, 0xc8ffe0, 0x11a4ee8
    reset, ice = 0xc89bf8, 0xc9037c
    ret = 0xd65f03c0

    # Mode, edge delay, initial source and cached-info flag from the probe.
    flags = a.number(9, 0xc8c8d8, 0xc8c8dc)
    need((flags & 0xffffffff, flags >> 32) == (3, 10), 'reset fields')
    a.field(0xc8c8e0, 'sx', 9, 8, 0x7f8)
    need(a.number(10, 0xc8c930) == 1, 'source and report defaults')
    a.field(0xc8c94c, 'sx', 31, 8, 0x608)
    a.field(0xc8c950, 'sw', 10, 8, 0x6e4)
    a.field(0xc8c96c, 'sb', 10, 8, 0x80e)
    a.field(0xc89a8c, 'lw', 0, 8, 0x6e4)
    a.target(0xc89a94, 0xcaa6e4)
    a.target(0xcab368, 0xcab42c, 0)
    a.field(0xcab438, 'lx', 0, 8, 0x830)
    a.field(0xcab6e8, 'lb', 8, 9, 0x813)
    a.field(0xcab6f0, 'lx', 8, 9, 0x858)

    thunks = {
        'boot_thread': a.cfi(0xc8bdd0, 0xc8bdd8, 0, 0xc89a70),
        'wrapper': a.cfi(0xc8c8a4, 0xc8c920, 10, 0xc8cb88),
        'transfer': a.cfi(0xc8c8c4, 0xc8c8c8, 9, 0xc8c2e0),
    }
    a.field(0xc8c8cc, 'sx', 9, 8, 0x8b8)
    a.field(0xc8c92c, 'sx', 10, 8, 0x8c0)
    a.field(0xcaaa48, 'lx', 23, 8, 0x8b8)
    need(a.w(0xcaaa74) == 0xd63f02e0, 'direct callback')
    a.target(0xc8c374, 0xc8c468, 'cbz')
    a.field(0xc8c47c, 'sw', 23, 31, 0x10)

    # Dummy check and the ordinary/engineering split.
    a.target(0xc8e7b8, 0xc8db7c)
    a.target(0xc8e7c0, 0xc8d2e0)
    a.target(0xc8e7c4, 0xc8bac0)
    need(a.number(25, 0xc956e0) == 3, 'dummy attempt count')
    a.target(0xc95708, write)
    a.target(0xc95720, read)
    a.target(0xc95730, 0xc95940, 0)
    a.target(0xc95738, 0xc95940, 0)
    a.target(0xc95920, 0xc956f4, 1)
    a.field(0xc95968, 'sb', 3, 8, 0x818)
    a.field(0xcacb10, 'lb', 9, 8, 0x818)
    a.target(0xcacb14, 0xcaa754, 'cbz')
    a.target(0xcacb6c, reset)
    need(a.number(24, 0xc956c8, 0xc956dc) == 0xa55a5aa5, 'dummy normal')
    need(a.number(26, 0xc956d4, 0xc956ec) == 0x5aa5a55b, 'dummy eng')
    a.field(0xcaa770, 'lb', 9, 8, 0x80b)
    a.target(0xcaa77c, 0xcaa78c, 'cbz')
    a.field(0xcaa79c, 'lw', 0, 8, 0x7f8)
    a.target(0xcaa7b4, reset)
    a.target(0xcaa7e0, ice)
    a.target(0xcaa838, 0xc91fa4)
    need(a.number(26, 0xcaa82c) == 1 and a.number(20, 0xcaa830) == 4, 'run profile')

    # Five DMA1 fields are read and written in the same order. X19 and X29
    # are represented by arbitrary abstract stack bases. No physical I/O.
    slots = [0x72104, 0x72108, 0x72114, 0x72118, 0x7211c]
    reads = a.io([(0xc91fb8, 0xc91fd0), (0xc91fd8, 0xc91fe4),
                  (0xc91fec, 0xc91ff8), (0xc92000, 0xc9200c),
                  (0xc92014, 0xc92024)], read, {19: 0x1000})
    need(reads == [(addr, 0x1000 + 4*i, 4) for i, addr in enumerate(slots)], 'DMA save')
    restored = a.io([(0xc9211c, 0xc92130), (0xc92138, 0xc92144),
                     (0xc9214c, 0xc92158), (0xc92160, 0xc9216c),
                     (0xc92174, 0xc92180), (0xc92188, 0xc92198),
                     (0xc921a0, 0xc921b0), (0xc921b8, 0xc921c8),
                     (0xc921d0, 0xc921e0)], write, {19: 0x1000})
    need(restored[:5] == [(addr, f'saved[{i}]', 4) for i, addr in enumerate(slots)], 'DMA restore')
    need(restored[5:] == [(0x41014, 0, 4), (0x72100, 0x02040000, 4),
                          (0x48006, 2, 1), (0x72100, 0x01040000, 4)], 'DMA after restore')

    # Entry to the extra reset depends on chip + 0x50.
    a.field(0xcaaba0, 'lb', 8, 8, 0x50)
    a.target(0xcaaba4, 0xcaac2c, 'cbz')
    prefix = a.io([(0xcaabcc, 0xcaabdc), (0xcaabfc, 0xcaac0c)], write, {})
    need(prefix == [(0x40040, 0x800000, 4), (0x40040, 0, 4)], 'DMA reset')
    initial = a.io([(0xcaac2c, 0xcaac40), (0xcaac60, 0xcaac74)], write, {27: 'IRAM'})
    ctrl = a.number(27, 0xcaac78, 0xcaac7c)
    body = a.io([(0xcaac9c, 0xcaacb4), (0xcaacd4, 0xcaace8),
                 (0xcaad08, 0xcaad1c), (0xcaad40, 0xcaad4c),
                 (0xcaad6c, 0xcaad78), (0xcaad98, 0xcaada4),
                 (0xcaadc4, 0xcaadd4), (0xcaadf4, 0xcaae04),
                 (0xcaae24, 0xcaae34)], write, {27: ctrl, 23: 'L-4'})
    need(initial + body == [
        (0x72104, 'IRAM', 4), (0x72108, 0x80000001, 4),
        (0x72114, 0x2725c, 4), (0x72118, 0x80000000, 4),
        (0x7211c, 'L-4', 4), (0x41016, 0, 1), (0x41017, 3, 1),
        (0x41016, 1, 1), (0x72100, 0x02000000, 4),
        (0x48006, 2, 1), (0x72100, 0x01000000, 4)
    ], 'DMA CRC register order or access width')
    polling = a.io([(0xcaae68, 0xcaae78), (0xcaaee4, 0xcaaef0)],
                   read, {27: ctrl, 29: 0x1000})
    need(polling == [(0x48006, 0xfe8, 1), (0x4101c, 0xfe8, 4)], 'DMA polling')
    need(a.number(23, 0xcaae54) == 51 and a.w(0xcaaec8) == 0x510006f7
         and a.w(0xcaaecc) == 0x71000aff, 'DMA counter')
    a.target(0xcaaec4, 0xcaaee4, 'tbnz')
    need(a.w(0xcaaec4) >> 19 & 31 == 1, 'DMA bit')
    a.target(0xcaaed0, 0xcaae58, 2)
    a.target(0xcaaf50, 0xcaa47c)
    a.target(0xcaafdc, 0xcaa8dc, 'cbz')
    a.target(0xcaafe0, 0xcab264, 'b')
    a.target(0xcab074, 0xc92100)
    need(a.calls(0xcaa6e4, 0xcaccfc, 0xc92100) == [0xcab074], 'unique restore')
    a.target(0xcab28c, 0xcaa200)
    a.target(0xcab294, 0xcab210, 'b')
    need(a.number(9, 0xcaa75c) == 3, 'retries')
    a.target(0xcab234, 0xcacbec, 0)
    a.target(0xcab240, 0xcaa770, 'b')
    a.target(0xcacc90, reset)

    # Jump table: reset type 1 goes through whole reset without flash, not
    # the code-reset helper. The ICE guard makes the later disable a no-op.
    jumps = [0xc89c58 + 4*i for i in image[0x1a97d00:0x1a97d04]]
    need(jumps == [0xc89c58, 0xc89cb8, 0xc89d00, 0xc89d4c], 'reset jump table')
    a.target(0xcab0b8, reset)
    need(a.number(0, 0xcab090) == 1, 'final reset mode')
    a.target(0xc89cd8, 0xc9231c)
    a.target(0xc89d1c, 0xc91e68)
    a.field(0xc89d7c, 'sw', 31, 8, 0x870)
    a.target(0xc923b4, write)
    a.target(0xc9241c, write)
    a.target(0xc92458, 0xc9246c, 'cbnz')
    a.target(0xcab0c8, ice)
    a.target(0xc90434, 0xc90470, 'cbnz')
    a.target(0xc9044c, 0xc90464, 'b')
    a.target(0xc9046c, 0xc90528, 'b')
    need(a.number(1, 0xc9239c, 0xc923a0) == 0xa0009878, 'whole reset first value')
    need(a.number(9, 0xc92338, 0xc9233c, 0xc9234c) == 0xa0019878, 'whole reset second value')
    need(a.number(8, 0xc95f10, 0xc95f1c) == 0x40050, 'reset address')
    need(a.number(9, 0xc9039c, 0xc903a0) == 0x1810621b, 'ICE close constant')
    need(a.number(10, 0xc9039c, 0xc903a0, 0xc903ac) == 0x18106225, 'ICE open constant')
    need(all(a.w(pc) == ret for pc in range(0xcaccfc, 0xcacd0c, 4)), 'flash helpers')
    need(a.w(0xcacd0c) == 0x2a1f03e0 and a.w(0xcacd10) == ret, 'dump flash helper')
    a.target(0xcacbac, 0xc94fac)
    a.target(0xcacbb0, 0xc91da0)
    need(not any(image[0x1e4f680 + i * 24 + 21] == 1 for i in range(17)), 'function table')

    # Delay multiplier derived from arch/arm64/lib/delay.c and stock.config.
    need('CONFIG_HZ=250' in config.splitlines(), 'HZ')
    one_ms = 250 * 1000 * 0x10c7
    need(one_ms == 0x40001ff0, 'delay unit')
    for rd, lo, hi in [(23, 0xc956c4, 0xc956d8), (21, 0xcaa754, 0xcaa760),
                       (23, 0xc92430, 0xc92438), (20, 0xcacb70, 0xcacb78),
                       (21, 0xc8d36c, 0xc8d370)]:
        need(a.number(rd, lo, hi) == one_ms, 'one ms setup')
    need(a.number(9, 0xc8d334, 0xc8d338, 0xc8d33c) == 5 * one_ms, 'AVDD delay')
    for first, end, count in [(0xc9573c, 0xc9591c, 30), (0xcab0d0, 0xcab210, 20),
                              (0xcaae58, 0xcaae68, 1), (0xc9243c, 0xc92450, 1)]:
        need(len(a.calls(first, end, delay)) == count, 'delay calls')
    a.target(0xc92450, 0xc9243c, 'cbnz')
    a.target(0xcacb94, 0xcacb80, 3)

    active = []
    for row in report['fbi']:
        if row['fbi_mode'] != 1:
            continue
        length = row['bytes']
        dest = int(row['iram_start'], 16)
        need(length % 4 == 0, 'unverified pad case')
        active.append(dict(block=row['name'], bytes=length, spi_len=length + 5,
                           crc_input_bytes=length - 4, crc_tail_address=hex(dest + length - 4),
                           expected_crc=row['crc']))
    need([b['spi_len'] for b in active] == [81925, 8197, 517], 'packet lengths')
    return dict(image_sha256=report['image_sha256'], verified_direct_branches=a.links,
                cfi_targets=thunks, reset_jumps=list(map(hex, jumps)),
                initial_source_mode=1, initial_reset_type=3, normal_reset_type=1,
                reset_delay_ms=flags >> 32, following_delay_ms=20,
                dummy_max_attempts=3, dummy_mismatch_delay_ms=30,
                snapshot_words=len(reads), conditional_dma_reset_writes=len(prefix),
                crc_setup_writes=len(initial + body), polling_max_reads=50,
                polling_delay_ms=1, restore_writes=len(restored), normal_blocks=active,
                firmware_executed=False, pid_confirmed=False)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image', type=Path)
    parser.add_argument('config', type=Path)
    args = parser.parse_args()
    for path in (args.image, args.config):
        st = path.stat()
        need(stat.S_ISREG(st.st_mode) and st.st_size <= 256 * 1024 * 1024,
             'expected bounded regular file')
    print(json.dumps(verify(args.image.read_bytes(), args.config.read_text()), indent=2))


if __name__ == '__main__':
    try:
        main()
    except (ValueError, KeyError, OSError, struct.error) as error:
        sys.exit(f'error: {error}')
