#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Краткий разбор локальной записи ACM с выводом phone display на BL8000."""
import argparse
from pathlib import Path
import re
import sys

# Interpret specific fields. Do not copy raw input lines, device IDs or bootargs.
LINE = re.compile(r"^\s*(display|panel|stream|planes|bandwidth|cadence)\s+(.+)$")
PAIR = re.compile(r"(?:^|\s)([a-z][a-z0-9_]*)=([^\s]{1,160})(?=\s|$)")
MASK = (
    "сброс или второй канал DSI", "режим DSI", "линии или VC",
    "такт PHY", "режим RDMA", "вертикальные интервалы",
    "нет разрешения DSI ядра", "размер RDMA", "пакеты DSC",
    "горизонтальные интервалы LK", "параметр передачи LK",
    "режим изменился", "не настроены команды видеорежима",
)


def number(d, key, base=10):
    raw = d.get(key, "")
    if re.fullmatch(r"-?[0-9]{1,10}" if base == 10 else r"[0-9a-fA-F]{1,8}", raw):
        return int(raw, base)
    return None


def blocks(text):
    block = {}
    for line in text.splitlines():
        match = LINE.match(line)
        if not match:
            continue
        label, body = match.groups()
        data = dict(PAIR.findall(body))
        if label == "display":
            if block:
                yield block
            block = {"display": data} if "stage" in data and "result" in data else {}
        elif block:
            block[label] = data
    if block:
        yield block


def flags(data, labels, masks):
    values = data.get("added", "").split(",")
    if len(values) != 2:
        return
    for name, mask, raw in zip(labels, masks, values):
        if not re.fullmatch(r"[a-fA-F0-9]{1,8}", raw):
            continue
        value = int(raw, 16)
        if value & mask:
            yield f"{name} — новые флаги ошибок 0x{value & mask:x} после начального снимка."


def summary(block):
    display = block["display"]
    panel = block.get("panel", {})
    stream = block.get("stream", {})
    p = block.get("planes", {})
    bw = block.get("bandwidth", {})
    cadence = block.get("cadence", {})
    if display["stage"] == "power-clock":
        yield "Приём экрана прервался на запросе PG_DISP. Сверьте время запуска дисплея и SCPSYS."
        return
    if number(display, "result") != 0:
        yield "Регистрация framebuffer не подтверждена. Сохраните stage, result и журнал загрузки."
        return
    if display["stage"] == "shadow-only" or number(p, "slots", 16) == 0:
        yield "Включён только буфер Linux. Запись в видеопамять заблокирована из-за несовпадения слоёв."
    if display.get("panel") in ("LS", "DJ"):
        yield f"Основная панель {display['panel']} принята от LK."
    fps = number(display, "fps100")
    measured = number(cadence, "rdma_est100")
    if fps:
        yield f"Поле загрузчика — {fps / 100:.2f} Гц."
    if measured:
        yield f"Оценка движения строк RDMA в Linux — {measured / 100:.2f} Гц."
    elif cadence:
        yield "Недостаточно данных для оценки развёртки в Linux."
    if panel.get("state") == "unknown":
        yield "Команда дисплея не подтверждена. Прекратите переключения до перезагрузки."
    elif panel.get("path") == "pwm-only":
        yield "Переключается только подсветка. Команды DSI отключены."
    mismatch = number(stream, "check", 16)
    if mismatch:
        reasons = [name for i, name in enumerate(MASK) if mismatch & (1 << i)]
        if reasons:
            yield "Отличия в проверке видеотракта — " + ", ".join(reasons) + "."
    elif mismatch is None and panel.get("stage") == "timing":
        yield "Режим не опознан. Из значения vfp=0 в старой диагностике нельзя получить тайминги."
    if number(p, "retired") == 1:
        yield "Контроллер подтвердил отключение вспомогательного слоя LK."
    elif p.get("stage") == "single":
        yield "При приёме обнаружен один активный слой."
    elif p.get("stage") == "keep-option":
        yield "Включён контрольный вариант с исходными слоями LK."
    elif number(p, "write") == 1:
        if p.get("stage") == "verify-done" and number(p, "err") == -11:
            yield "Запись OVL выполнена, но не подтверждена следующая граница RDMA. Сохраните строку planes."
        else:
            yield "Переключение слоя начато, подтверждение не получено."
    elif p:
        yield "Передача вспомогательного слоя не подтверждена. Проверьте поля planes."
    slots = number(p, "slots", 16)
    match = number(display, "match", 16)
    if (number(display, "shows") and number(display, "preview") == 0 and
            slots in (1, 4, 5) and match is not None):
        if slots == match:
            yield "При закрытии теста байты рисунка совпали во всех целевых кадрах."
        else:
            yield "При закрытии теста данные кадра отличались от рисунка. Сохраните журнал."
    yield from flags(stream, ("DSI", "RDMA"), (0x5000, 0x18))
    yield from flags(p, ("Основной OVL", "Дополнительный OVL"), (0x1e4, 0x1e4))
    if number(bw, "vote") == 0:
        yield "Запросы пропускной способности зарегистрированы."
        if number(bw, "hw") == 0:
            srt, hrt = number(bw, "srt"), number(bw, "hrt")
            s100, h30 = number(bw, "srt100"), number(bw, "hrt30")
            if None not in (srt, hrt, s100, h30):
                if s100 < srt // 100 or h30 < (hrt + 29) // 30:
                    yield "Значение регистров DVFSRC ниже запроса дисплея."
        else:
            yield "Показания DVFSRC не получены."
    elif number(bw, "vote") is not None:
        yield "Заявка на полосу дисплея не подтверждена."
    if number(bw, "clock_vote") == 0 and number(bw, "hw") == 0:
        vopp, request = number(bw, "vopp"), number(bw, "req", 16)
        if vopp in (1, 2) and request is not None and ((request >> 4) & 7) < 4 - vopp:
            yield "Значение запроса VCORE ниже уровня, установленного для такта экрана."


def report(text):
    count = 0
    for count, block in enumerate(blocks(text), 1):
        print(f"Снимок {count}")
        for line in summary(block):
            print("  " + line)
    return count


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("logs", nargs="+", type=Path)
    args = parser.parse_args()
    missing = False
    for i, path in enumerate(args.logs, 1):
        try:
            with path.open("rb") as source:
                data = source.read(8 * 1024 * 1024 + 1)
        except OSError:
            parser.error(f"Не удалось прочитать файл {i}.")
        if len(data) > 8 * 1024 * 1024:
            parser.error(f"Файл {i} больше 8 МиБ.")
        print(f"Файл {i}")
        if not report(data.decode("utf-8", "replace")):
            print("  Строки phone display не обнаружены.")
            missing = True
    print("Наличие картинки и отсутствие рывков подтверждаются наблюдением на телефоне.")
    return int(missing)


if __name__ == "__main__":
    sys.exit(main())
