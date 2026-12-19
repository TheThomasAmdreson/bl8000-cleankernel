#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Read the symbol and initialization directories of the stock BL8000 Image.

The offsets are specific to the uncompressed BL8000 kernel. No executable
code from the Image is loaded. ELF, System.map and prior runs are not used.
"""
from argparse import ArgumentParser
from bisect import bisect_right
from collections import defaultdict
from hashlib import sha256
from pathlib import Path
from struct import unpack_from
import sys

IMAGE = 'd3e99b245c0bf891e009d77b1ff56816b5f0f5f2abb33f5432ab4df801059c35'
BASE = 0xffffff8008080000
ADDR = 0x1202400
COUNT = 0x134a900
NAMES = 0x134aa00
MARKERS = 0x16c8100
TOKENS = 0x16c9600
INDEX = 0x16c9a00
CFI_FIRST = 0x11cee00
CFI_LAST = 0x11f4d0c


class Image:
    def __init__(self, path):
        self.data = Path(path).read_bytes()
        if sha256(self.data).hexdigest() != IMAGE:
            raise ValueError('expected uncompressed vendor-4.19.Image from BL8000')
        self.size = self.u64(COUNT)
        self.names = defaultdict(list)
        self.labels = defaultdict(list)
        dictionary = []
        for offset in unpack_from('<256H', self.data, INDEX):
            pos = TOKENS + offset
            end = self.data.index(b'\0', pos, INDEX)
            dictionary.append(self.data[pos:end])
        pos = NAMES
        for n in range(self.size):
            if n % 256 == 0:
                pos = NAMES + self.u64(MARKERS + (n // 256) * 8)
            length = self.data[pos]
            pos += 1
            text = b''.join(dictionary[t] for t in self.data[pos:pos + length])
            pos += length
            value = self.u64(ADDR + 8 * n)
            kind = chr(text[0])
            name = text[1:].decode('ascii')
            self.names[value - BASE].append((kind, name))
            self.labels[name].append(value - BASE)
        self.addresses = sorted(self.names)

    def u64(self, addr):
        return unpack_from('<Q', self.data, addr)[0]

    def cfi_target(self, offset):
        if CFI_FIRST <= offset <= CFI_LAST:
            insn, = unpack_from('<I', self.data, offset)
            if insn >> 26 == 5:  # AArch64 B imm26 (signed, scaled by four)
                disp = insn & 0x03ffffff
                return offset + (((disp ^ 0x02000000) - 0x02000000) * 4)
        return offset

    def labels_at(self, offset):
        return [name for kind, name in self.names.get(offset, ())]

    def nearby(self, offset):
        index = bisect_right(self.addresses, offset) - 1
        if index < 0:
            return []
        start = self.addresses[index]
        return [(name, offset - start) for name in self.labels_at(start)]

    def startup(self):
        # Console initcalls run separately, irrespective of where the
        # corresponding array happens to be linked in the file.
        sections = [('console', '__con_initcall_start', '__con_initcall_end')]
        levels = ['early', '0', '1', '2', '3', '4', '5', 'rootfs', '6', '7']
        labels = ['__initcall_start']
        labels += ['__initcall' + s + '_start' for s in levels[1:]]
        labels.append('__initcall_end')
        sections += list(zip(levels, labels, labels[1:]))
        for level, begin, end in sections:
            lo, hi = self.labels[begin][0], self.labels[end][0]
            for slot in range(lo, hi, 8):
                entry = self.u64(slot) - BASE
                target = self.cfi_target(entry)
                marker = [s for s in self.labels_at(slot) if s.startswith('__initcall_')
                          and s not in ('__initcall_start', '__initcall_end')]
                sync = level.isdigit() and any(s.endswith(level + 's') for s in marker)
                label = level + 's' if sync else level
                yield (label, slot, entry, target, self.labels_at(target), marker)


def bare(name):
    return name.split('$', 1)[0].split('.llvm.', 1)[0]


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument('image')
    select = parser.add_mutually_exclusive_group()
    select.add_argument('--initcalls', action='store_true')
    select.add_argument('--symbol', action='append', metavar='NAME')
    select.add_argument('--offset', action='append', type=lambda s: int(s, 0))
    args = parser.parse_args()
    image = Image(args.image)
    if args.initcalls:
        print('level\tslot\tentry\tbody\tbody_labels\tregistration')
        for level, at, ptr, fn, labels, reg in image.startup():
            print(f'{level}\t{at:#010x}\t{ptr:#010x}\t{fn:#010x}\t'
                  f'{"|".join(labels)}\t{"|".join(reg)}')
    elif args.offset:
        print('offset\tnearest_label\tdelta')
        for addr in args.offset:
            for name, distance in image.nearby(addr):
                print(f'{addr:#010x}\t{name}\t{distance:#x}')
    else:
        print('va\toffset\tstorage\ttype\tsymbol')
        for addr in image.addresses:
            for kind, name in image.names[addr]:
                if args.symbol and name not in args.symbol and bare(name) not in args.symbol:
                    continue
                place = 'Image' if 0 <= addr < len(image.data) else 'outside file'
                print(f'{BASE + addr:#018x}\t{addr:#010x}\t{place}\t{kind}\t{name}')


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError) as error:
        sys.exit(str(error))
