#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Офлайн-проверка переданных LK данных экрана Blackview BL8000."""

import argparse
from pathlib import Path
import re
import struct
import sys


MAX_FDT = 2 * 1024 * 1024  # arch/arm64/include/asm/boot.h
TAG = b"atag,videolfb"
WIDTH, HEIGHT = 1080, 2460
STRIDE = ((WIDTH + 31) & ~31) * 4
FRAME = STRIDE * ((HEIGHT + 31) & ~31)
VRAM = (3 * FRAME + 65535) & ~65535
PANELS = {
    b"ili7807s_fhdp_dsi_vdo_auo_rt4831_ls": ("LS", b"truly,ili7807s,120hz,vdo"),
    b"ili7807s_fhdp_dsi_vdo_auo_rt4831_dj": ("DJ", b"truly,ili7807s,120hz,vdo,dj"),
}
PROPERTIES = {
    TAG, b"compatible", b"reg", b"ranges", b"#address-cells", b"#size-cells",
    b"status", b"device_type", b"no-map", b"reusable", b"phandle",
    b"linux,phandle", b"remote-endpoint",
}


def require(condition, message):
    if not condition:
        raise ValueError(message)


def read_fdt(data):
    """Keep only the properties used below. Never echo input strings or paths."""
    require(len(data) >= 40, "Короткий заголовок FDT")
    magic, size, tree, strings, mem, version, compat, _, slen, tlen = struct.unpack_from(
        ">10I", data)
    require(magic == 0xd00dfeed and version == 17 and compat <= 17,
            "Ожидается бинарный FDT v17, полученный после работы LK")
    end = tree + tlen
    require(40 <= mem and mem % 8 == 0 and mem + 16 <= tree and tree % 4 == 0
            and end <= strings and strings + slen <= size == len(data),
            "Некорректные границы секций FDT")
    while mem + 16 <= tree:
        if data[mem:mem + 16] == bytes(16):
            break
        mem += 16
    else:
        raise ValueError("Оборванная таблица резервов FDT")
    nodes, stack = {}, []
    pos = tree
    while pos + 4 <= end:
        token, = struct.unpack_from(">I", data, pos)
        pos += 4
        if token == 1:  # FDT_BEGIN_NODE
            last = data.find(b"\0", pos, end)
            require(last >= pos, "Оборванное имя узла")
            name = data[pos:last]
            require(b"/" not in name and bool(name) == bool(stack) and len(stack) < 64,
                    "Некорректный узел FDT")
            path = stack[-1] + b"/" + name if stack else b""
            require(len(path) < 4096 and path not in nodes, "Некорректный путь в FDT")
            nodes[path] = {}
            stack.append(path)
            pos = (last + 4) & ~3
        elif token == 2:  # FDT_END_NODE
            require(stack, "Несогласованные узлы FDT")
            stack.pop()
        elif token == 3:  # FDT_PROP
            require(stack and pos + 8 <= end, "Оборванное свойство FDT")
            length, offset = struct.unpack_from(">II", data, pos)
            pos += 8
            start = strings + offset
            last = data.find(b"\0", start, strings + slen)
            require(start < last and pos + length <= end, "Некорректное свойство FDT")
            name = data[start:last]
            if name in PROPERTIES:
                node = nodes[stack[-1]]
                require(name not in node, "Дублирование свойства FDT")
                node[name] = data[pos:pos + length]
            pos = (pos + length + 3) & ~3
        elif token == 4:  # FDT_NOP
            continue
        elif token == 9:  # FDT_END
            require(not stack and nodes and pos == end, "Некорректное завершение FDT")
            return nodes
        else:
            raise ValueError("Неизвестный маркер FDT")
    raise ValueError("Нет завершающего маркера FDT")


def enabled(node):
    return node.get(b"status", b"okay\0") in (b"ok\0", b"okay\0")


def compatible(node, name):
    return name in node.get(b"compatible", b"").split(b"\0")


def selected_panel(nodes):
    """Follow the DSI host's outgoing endpoint, not the order of panel nodes."""
    hosts = [p for p, n in nodes.items() if p in (b"/dsi", b"/dsi@14013000")
             and enabled(n) and compatible(n, b"mediatek,mt6877-dsi")]
    if len(hosts) != 1:
        return None
    host = hosts[0]
    source = nodes.get(host + b"/ports/port/endpoint", {})
    remote = source.get(b"remote-endpoint", b"")
    if len(remote) != 4 or remote in (bytes(4), b"\xff" * 4):
        return None
    targets = [p for p, n in nodes.items()
               if n.get(b"phandle", n.get(b"linux,phandle")) == remote]
    if len(targets) != 1:
        return None
    for i, (panel, compat) in enumerate(PANELS.values(), 1):
        panel_path = host + b"/panel%d@0" % i
        node = nodes.get(panel_path, {})
        if (targets[0] == panel_path + b"/port/endpoint" and enabled(node)
                and compatible(node, compat)):
            return panel
    return None


def check_reservation(nodes, base, size):
    """Require the map=1 framebuffer mblock and check its physical extent."""
    reserved = nodes.get(b"/reserved-memory", {})
    for node in (nodes[b""], reserved):
        if any(node.get(k) != b"\0\0\0\x02" for k in (b"#address-cells", b"#size-cells")):
            return "не подтверждены 64-битные ячейки reg"
    if not enabled(reserved) or reserved.get(b"ranges") != b"":
        return "неподдерживаемая адресация /reserved-memory"
    backed = False
    matches = 0
    for path, node in nodes.items():
        if not enabled(node):
            continue
        bank = path.count(b"/") == 1 and node.get(b"device_type") == b"memory\0"
        child = path.startswith(b"/reserved-memory/") and path.count(b"/") == 2
        if not (bank or child) or b"reg" not in node:
            continue
        reg = node[b"reg"]
        if not reg or len(reg) % 16:
            return "неверная длина reg в описании памяти"
        for start, length in struct.iter_unpack(">QQ", reg):
            if start + length > 1 << 64:
                return "переполнение адреса в reg"
            if bank:
                backed |= start <= base and base + size <= start + length
            elif length and start < base + size and base < start + length:
                if not (len(reg) == 16 and (start, length) == (base, size)
                        and re.fullmatch(rb"/reserved-memory/mblock-[0-9]+-framebuffer", path)
                        and compatible(node, b"mediatek,framebuffer")):
                    return "пересечение с иным резервом или несовпадение диапазонов"
                if b"reusable" in node or b"no-map" in node:
                    return "неожиданный флаг reusable или no-map"
                matches += 1
    if matches != 1:
        return "нет единственного подходящего mblock для экрана"
    if not backed:
        return "диапазон не подтверждён узлом оперативной памяти"
    return None


def inspect(data, tag_only=False):
    nodes = None
    if tag_only:
        tag = data
    else:
        nodes = read_fdt(data)
        chosen = [node for path, node in nodes.items() if path in (b"/chosen", b"/chosen@0")]
        if len(chosen) != 1 or TAG not in chosen[0]:
            print("Нет однозначного /chosen/atag,videolfb. Раздельные поля DTBO не подходят.")
            return 1
        tag = chosen[0][TAG]
    require(len(tag) >= 20, "Оборванный заголовок atag,videolfb")
    base, found, fps, size = struct.unpack_from("<QIII", tag)
    name = tag[20:].split(b"\0", 1)[0]
    if name not in PANELS:
        print("Имя панели в теге не соответствует известным вариантам LS и DJ.")
        return 1
    panel, _ = PANELS[name]
    # LK +0x4f30 counts an extra word if the terminating NUL ends a word.
    offset = 20 + 4 * ((len(name) + 5) // 4)
    require(len(tag) == offset + 8, "Неожиданная длина atag,videolfb")
    x, y = struct.unpack_from("<II", tag, offset)
    errors = []
    print(f"Панель по метке LK — {panel}.")
    if found != 1:
        errors.append("LK не подтвердил подключение панели")
    if (x >> 16, y >> 16) != (len(name), len(name)):
        errors.append("не совпали длины имени в словах геометрии")
    if (x & 65535, y & 65535) != (WIDTH, HEIGHT):
        errors.append("геометрия не соответствует 1080 × 2460")
    if size != VRAM or base % 65536 or not (0x40000000 <= base <= 0x80000000 - VRAM):
        errors.append("не совпал размер, диапазон или выравнивание VRAM")
    if not errors:
        print(f"Физический диапазон [0x{base:x}, 0x{base + size:x}), объём 0x{size:x}.")
        print(f"{WIDTH} × {HEIGHT}, BGRA8888, шаг {STRIDE} байт, страница 0x{FRAME:x} байт.")
        print(f"Кандидаты основного слоя — 0x{base:x} и 0x{base + 2 * FRAME:x}.")
        if fps == 0:
            print("Поле частоты нулевое, заводское ядро подставляет 60 Гц.")
        else:
            print(f"Частота из тега — {fps / 100:.2f} Гц.")
    if nodes is not None:
        if not compatible(nodes[b""], b"mediatek,MT6877"):
            errors.append("корень дерева не подтверждает MT6877")
        selected = selected_panel(nodes)
        print(f"Выбор в графе DSI — {selected or 'не установлен'}.")
        if selected != panel:
            errors.append("граф DSI не подтверждает метку LK")
        issue = check_reservation(nodes, base, size)
        if issue:
            errors.append(issue)
        else:
            print("Именованный резерв экрана и диапазон RAM совпадают с тегом.")
    else:
        print("Проверен только тег. Резерв памяти и граф DSI не проверены.")
    for issue in errors:
        print(f"Ограничение — {issue}.")
    print("Текущая страница вывода, подсветка и владение памятью по тегу не определяются.")
    return int(bool(errors))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tag", action="store_true", help="входной файл содержит только atag,videolfb")
    parser.add_argument("file", type=Path, help="локальная копия /sys/firmware/fdt или тега")
    args = parser.parse_args()
    limit = 2048 if args.tag else MAX_FDT
    try:
        with args.file.open("rb") as stream:
            data = stream.read(limit + 1)
        require(len(data) <= limit, "Файл превышает допустимый размер")
        return inspect(data, args.tag)
    except OSError:
        print("Не удалось прочитать входной файл.", file=sys.stderr)
    except ValueError as exc:
        print(exc, file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main())
