#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Decode the two BL8000 factory FDT inputs as text, before any LK fixups.

No dtc, overlay application or boot image manipulation.  Property order, raw
phandles, __symbols__ and relocation records are retained. The renderer does
not infer C preprocessor names or labels that do not survive compilation.
"""
import argparse
from hashlib import sha256
from pathlib import Path
import struct
import re
import textwrap

LK_OFFSET = 0x15ad50
LK_PAYLOAD = 'e449e9ad62fc58785caa77ee5ee0bfb699662226bd9ea44ae9150ae1ac477e96'
LK_FDT = 'f98edb3ae5b5d973550e7736da13ade7b8dbbaa841d84e51dbd89c49f3b85882'
BOARD_DTBO = '046273401cb1e9b3fc7a824dd154149bdfda290ad359f198b1cf8c1da2ffb26c'


def extract(data):
    digest = sha256(data).hexdigest()
    if digest == LK_PAYLOAD:
        size, = struct.unpack_from('>I', data, LK_OFFSET + 4)
        data = data[LK_OFFSET:LK_OFFSET + size]
        digest = sha256(data).hexdigest()
    if digest not in (LK_FDT, BOARD_DTBO):
        raise ValueError('unrecognized BL8000 input')
    return data, digest


def read_name(data, pos):
    end = data.index(b'\0', pos)
    return data[pos:end].decode('ascii'), end + 1


def records(data):
    magic, size, tree, strings, mem, version, compat, cpu, slen, tlen = \
        struct.unpack_from('>10I', data)
    if (magic, size, version, compat, cpu) != (0xd00dfeed, len(data), 17, 16, 0):
        raise ValueError('unsupported header')
    if mem + 16 > tree or tree + tlen > strings or strings + slen > size:
        raise ValueError('bad section boundaries')
    while mem < tree:
        address, nbytes = struct.unpack_from('>QQ', data, mem)
        if not nbytes:
            break
        yield 'reserve', address, nbytes
        mem += 16
    table = data[strings:strings + slen]
    depth = 0
    pos = tree
    while pos < tree + tlen:
        token, = struct.unpack_from('>I', data, pos)
        pos += 4
        if token == 1:
            name, pos = read_name(data, pos)
            yield 'node', name, depth
            depth += 1
        elif token == 2:
            depth -= 1
            if depth < 0:
                raise ValueError('unmatched end of node')
            yield 'close', '', depth
        elif token == 3:
            length, off = struct.unpack_from('>II', data, pos)
            pos += 8
            if pos + length > tree + tlen or off >= slen:
                raise ValueError('invalid property')
            name = read_name(table, off)[0]
            yield 'property', name, data[pos:pos + length]
            pos += length
        elif token == 4:
            pass
        elif token == 9:
            if depth:
                raise ValueError('unterminated node')
            return
        else:
            raise ValueError(f'unknown token {token} at {pos - 4:#x}')
        pos = (pos + 3) & ~3
    raise ValueError('no FDT_END')


def quoted(value):
    value = value.decode('ascii').replace('\\', '\\\\').replace('"', '\\"')
    return '"' + value.replace('\t', '\\t').replace('\n', '\\n').replace('\r', '\\r') + '"'


def prop_lines(indent, name, data):
    if not data:
        return [indent + name + ';']
    prefix = indent + name + ' = '
    if data[-1] == 0 and re.fullmatch(rb'(?:[\t\r\n -~]+\x00)+', data):
        values = [quoted(part) for part in data[:-1].split(b'\0')]
        return [prefix + (',\n' + indent + '\t').join(values) + ';']
    if len(data) % 4:
        start, end = '[', ']'
        text = ' '.join(f'{v:02x}' for v in data)
    else:
        start, end = '<', '>'
        text = ' '.join(f'0x{v:x}' for v, in struct.iter_unpack('>I', data))
    if len(prefix.expandtabs()) + len(text) + 3 <= 100:
        return [prefix + start + text + end + ';']
    return [prefix + start] + [indent + '\t' + line for line in
                               textwrap.wrap(text, width=74, break_long_words=False)] + \
        [indent + end + ';']


def render(data, digest):
    yield '/* BL8000 stock FDT decoded by scripts/bl8000/fdt_source.py.'
    yield ' * Input FDT SHA-256 ' + digest
    yield ' * Static source before LK adds live memory and calibration data.'
    yield ' */'
    yield '/dts-v1/;'
    if digest == BOARD_DTBO:
        yield '/plugin/;'
    depth = 0
    for op, key, val in records(data):
        if op == 'reserve':
            yield f'/memreserve/ 0x{key:x} 0x{val:x};'
        elif op == 'node':
            yield ''
            yield '\t' * depth + (key or '/') + ' {'
            depth += 1
        elif op == 'property':
            yield from prop_lines('\t' * depth, key, val)
        elif op == 'close':
            depth -= 1
            yield '\t' * depth + '};'


if __name__ == '__main__':
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('input', type=Path, help='LK payload, embedded FDT or board DTBO')
    args = cli.parse_args()
    print('\n'.join(render(*extract(args.input.read_bytes()))))
