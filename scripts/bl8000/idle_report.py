#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Краткая сводка BL8000 0.4.2–0.13.3 по сохранённому выводу phone history."""
import argparse
from dataclasses import dataclass
from pathlib import Path
import re
import sys

PHASES = {"unavailable", "cabled", "observe", "guard", "armed", "first", "open", "last", "settle"}


@dataclass
class Sample:
    ms: int
    trial: int
    phase: str
    role: str
    changes: int
    cpus: int
    usage: int
    time: int
    held: int
    effective: int
    edge: int
    abort: int
    guard_error: int
    temp: int | None
    ddr: int | None
    detected: int
    flags: tuple
    golden: str
    sodi: str
    infra: str
    usb_irq: int | None
    rx: int | None
    tx: int | None
    handoff: str
    remain: int
    udc: str
    policy: str
    layout: bool
    eligible: bool
    charger_type: int | None
    hz: int | None
    display_epoch: int | None
    latched: tuple
    touch_frames: int | None
    touch_rejected: int | None
    touch_epoch: int | None
    infra_failure: str = "-"
    infra_dcm_boot: str = "-"


BOOT_EMI = {
    "reference": "три контрольных поля при загрузке совпали с заводским образцом",
    "other": "значения при загрузке отличались от заводского образца",
    "partial": "при загрузке одно или два контрольных слова состояли из единиц",
    "all_ones": "при загрузке все три контрольных слова состояли из единиц",
    "all_zero": "при загрузке все три контрольных слова состояли из нулей",
    "unknown": "согласованных данных о трёх контрольных словах при загрузке нет",
}


def infra_lines(rows):
    lines = []
    for code, words in (("1", "по смещению 0x178"), ("2", "по смещению 0x17c"),
                        ("3", "по смещениям 0x178 и 0x17c")):
        count = sum(r.infra_failure == code for r in rows)
        if count:
            lines.append(f"INFRA — {words} получено 0xffffffff. Снимков с таким чтением {count}. "
                         "Состояние этой пары не подтверждено.")
    if any(r.infra_failure == "mapping" for r in rows):
        lines.append("В журнале есть отказ при получении доступа к паре INFRA.")
    boot = {s.infra_dcm_boot for s in rows} - {"-", "unknown"}
    if len(boot) > 1:
        lines.append("Сведения DCM о загрузке расходятся. Сопоставление с INFRA пропущено.")
    elif boot:
        description = BOOT_EMI[next(iter(boot))]
        lines.append(f"DCM — {description}. Это другие смещения того же банка. "
                     "Они не показывают его состояние в момент снимка.")
    elif any(s.infra_dcm_boot == "unknown" for s in rows):
        lines.append("DCM — " + BOOT_EMI["unknown"] + ".")
    return lines


def integer(raw, base=10):
    if not re.fullmatch(r"-?[0-9]{1,20}" if base == 10 else r"[a-fA-F0-9]{1,8}", raw):
        raise ValueError()
    return int(raw, base)


def sample(line):
    if not line.startswith("t_ms=") or len(line) > 1024:
        return None
    try:
        pairs = line.strip().split()
        d = dict(p.split("=", 1) for p in pairs)
        if len(pairs) != len(d):
            return None
        if d["phase"] not in PHASES or d["role"] not in ("none", "device", "host", "-"):
            return None
        flags = tuple(None if num == "-" else integer(num, 16)
                      for f in ("added_stream", "added_ovl")
                      for num in (["-", "-"] if d[f] == "-" else d[f].split(",")))
        if len(flags) != 4 or len(d["uses"].split(",")) != 4:
            return None
        def number(key):
            return integer(d[key])
        def choice(key, allowed):
            return d[key] if d.get(key) in allowed else "-"
        def counter(key):
            n = integer(d[key]) if d.get(key) not in (None, "-") else -1
            return n if n >= 0 else None
        policy = choice("policy", {"auto", "observe", "compare"})
        if "policy" in d and policy == "-":
            return None
        rate = counter("hz")
        if rate not in (60, 90, 120):
            rate = None
        infra_failure = "-"
        if d.get("infra") == "unavailable":
            if d.get("infra_cause") == "all_ones":
                infra_failure = choice("infra_invalid", {"1", "2", "3"})
            elif d.get("infra_cause") == "mapping" and d.get("infra_invalid") == "0":
                infra_failure = "mapping"
        return Sample(number("t_ms"), number("trial"), d["phase"], d["role"], number("changes"),
                      integer(d["cpus"], 16), integer(d["uses"].split(",")[3]), number("time3_us"),
                      number("held_us"), number("effective_us"), number("edge"), number("abort"),
                      number("guard_err"), None if d["soc_mc"] == "-" else number("soc_mc"),
                      None if d["dram"] == "-" else number("dram"), number("detect"), flags,
                      choice("golden", {"lk60", "image120", "mixed", "unavailable"}),
                      choice("sodi", {"match", "different", "unknown"}),
                      choice("infra", {"match", "different", "unavailable"}),
                      counter("irq_usb"), counter("rx"), counter("tx"),
                      d.get("handoff", "none"), integer(d.get("remain_ms", "0")),
                      d.get("udc", "-"), policy, d.get("layout") == "1",
                      d.get("eligible") == "1", counter("type"), rate,
                      counter("rate_changes"),
                      tuple(choice(k, {"0", "1"}) for k in
                            ("rdma_uf", "rdma_abnormal", "dsi_uf", "dsi_relay")),
                      counter("touch_frames"), counter("touch_rejected"), counter("touch_epoch"),
                      infra_failure, choice("infra_dcm_boot", BOOT_EMI))
    except (ValueError, KeyError, IndexError):
        return None


def stable(a, b):
    # A constraint change itself wakes CPUs. Ignore both sides of any edge.
    if (a.phase == "settle" or a.edge or b.edge or a.abort or b.abort or a.guard_error or b.guard_error or
            not a.cpus or a.usage > b.usage or a.time > b.time or
            not 0 < b.ms - a.ms <= 21000):
        return False
    return (a.phase, a.role, a.changes, a.trial, a.cpus, a.held, a.detected,
            a.hz, a.display_epoch, a.policy, a.charger_type, a.udc) == (
            b.phase, b.role, b.changes, b.trial, b.cpus, b.held, b.detected,
            b.hz, b.display_epoch, b.policy, b.charger_type, b.udc)


def handoffs(rows):
    """Only print controlled labels. A wrapped RAM ring may omit either edge."""
    end = {"ready": "UDC сохранял configured по опросам 2 с", "expired": "предел времени",
           "cancel": "отмена"}
    first = configured = None
    deadline = previous = 0
    for r in rows:
        if first and (r.ms > deadline + 500 or not 0 <= r.ms - previous <= 2200 or
                      (r.phase == "settle" and r.ms + r.remain != deadline)):
            yield f"Переход USB с {first.ms/1000:.3f} с, разрыв журнала. Завершение неизвестно."
            first = configured = None
        previous = r.ms
        if r.phase == "settle":
            if not 0 < r.remain <= 8000:
                yield f"Некорректный таймер USB на {r.ms/1000:.3f} с."
                continue
            if not first:
                first = r
                deadline = r.ms + r.remain
            if r.udc == "configured" and r.role == "device" and not configured:
                configured = r
            continue
        if first:
            stamp = "нет отметки configured" if not configured else (
                f"первое configured на {configured.ms/1000:.3f} с")
            yield (f"Переход USB от {first.ms/1000:.3f} до {r.ms/1000:.3f} с, "
                   f"{stamp}, {end.get(r.handoff, 'смена режима или пропуск')}, "
                   f"запрос после перехода {r.held} мкс.")
            first = configured = None
    if first:
        yield f"Переход USB с {first.ms/1000:.3f} с, конец отсутствует в журнале."


def describe(rows):
    if not rows:
        return ["Нет полных строк phone history. Сохраните вывод без переноса длинных строк."]
    lines = [f"Снимков {len(rows)}, время от старта {rows[0].ms / 1000:.1f}–{rows[-1].ms / 1000:.1f} с."]
    for name, group in (
            ("Телефон в роли USB-устройства", [s for s in rows if s.role == "device"]),
            ("Роль USB none и CHRDET=0", [s for s in rows if s.role == "none" and s.detected == 0])):
        temps = [r.temp for r in group if r.temp is not None]
        rates = [r.ddr for r in group if r.ddr is not None and r.ddr > 0]
        if not group:
            lines.append(f"{name} — нет наблюдений.")
            continue
        temp = f"от {min(temps)/1000:.1f} до {max(temps)/1000:.1f} °C" if temps else "нет показаний"
        ddr = f"{min(rates)}–{max(rates)}" if rates else "нет показаний"
        lines.append(f"{name} — {len(group)} снимков, SoC {temp}, DRAM {ddr}.")
    if any(s.guard_error or s.abort for s in rows):
        lines.append("Есть ошибки запроса или прерванные сравнения. Такие интервалы исключены.")
    lines.extend(handoffs(rows))
    if any(s.policy == "-" and s.held and (s.role != "none" or s.detected != 0)
           and not (s.phase == "settle" and s.held == 350 and s.role in ("device", "none")
                    and s.handoff in ("wait", "stable") and 0 < s.remain <= 8000) for s in rows):
        lines.append("Обнаружен неожиданный запрос при подключении. Проверьте смену роли USB.")
    current = [r for r in rows if r.policy != "-"]
    if current:
        active = [r for r in current if r.policy == "auto" and r.eligible and r.layout]
        lost = [r for r in active if r.held != 350 or r.guard_error or not 0 <= r.effective <= 350]
        lines.append(f"Автоматическая защита вывода — подходящих снимков {len(active)}, "
                     f"неподтверждённых ограничений 350 мкс {len(lost)}.")
        if lost:
            lines.append(f"Первый пропуск ограничения на {lost[0].ms/1000:.3f} с.")
        if any(r.policy == "observe" and r.held for r in current):
            lines.append("Собственный запрос сохранился в режиме наблюдения.")
        for code, label in ((1,"SDP"), (2,"CDP"), (3,"нестандартный"), (4,"DCP")):
            group = [r for r in current if r.charger_type == code and r.detected == 1]
            if group:
                protected = sum(r.held == 350 and 0 <= r.effective <= 350 and not r.guard_error
                                for r in group)
                lines.append(f"BC1.2 {label} — снимков {len(group)}, с ограничением {protected}.")
        hz = sorted({r.hz for r in current if r.hz is not None})
        if hz:
            lines.append("Режимы по таймингам DSI — " + ", ".join(map(str, hz)) + " Гц.")
        for i, name in enumerate(("RDMA underflow", "RDMA abnormal", "DSI underflow", "DSI relay")):
            first = next((r for r in current if r.latched[i] == "1"), None)
            if first:
                lines.append(f"{name} — флаг замечен на {first.ms/1000:.3f} с. "
                             "Момент появления и число событий по флагу неизвестны.")
    for title, key in [("Пороги RDMA", "golden"), ("MMSYS", "sodi"), ("INFRA", "infra")]:
        values = sorted({getattr(s, key) for s in rows} - {"-"})
        if values:
            lines.append(title + " — " + ", ".join(values) + ".")
    lines.extend(infra_lines(rows))
    for j, name in enumerate(("DSI", "RDMA", "OVL основной", "OVL дополнительный")):
        first = next((s for s in rows if s.flags[j]), None)
        if first:
            lines.append(f"{name} — впервые в выборке новые биты 0x{first.flags[j]:x} "
                         f"на {first.ms/1000:.1f} с, роль {first.role}.")
    # Report individual experiments. Never combine observations from two
    # different commands, CPU masks, transitions or boot sessions.
    pairs = [(a, b) for a, b in zip(rows, rows[1:]) if stable(a, b)]
    if current:
        mismatch = [(a,b) for a,b in pairs if a.policy == b.policy == 'auto' and a.held == 350
                    and 0 <= a.effective <= 350 and 0 <= b.effective <= 350 and a.usage < b.usage]
        if mismatch:
            lines.append(f"При ограничении вырос счётчик state3 в {len(mismatch)} интервалах. "
                         "Проверьте governor и сохранение ограничения.")
        observed = [(a,b) for a,b in pairs if a.touch_epoch is not None and a.touch_epoch == b.touch_epoch
                    and all(x is not None and y is not None and x <= y for x,y in
                            ((a.touch_frames,b.touch_frames),(a.touch_rejected,b.touch_rejected)))]
        if observed:
            frames = sum(b.touch_frames - a.touch_frames for a,b in observed)
            rejected = sum(b.touch_rejected - a.touch_rejected for a,b in observed)
            lines.append(f"Сенсор за сопоставимые интервалы — {frames} корректных кадров, "
                         f"{rejected} отклонено. Кадры не равны числу касаний.")
    wired = [(a, b) for a, b in pairs if a.role == "device" and
             all(x is not None and y is not None and y >= x for x, y in (
                 (a.usb_irq, b.usb_irq), (a.rx, b.rx), (a.tx, b.tx)))]
    if wired:
        secs = sum(b.ms - a.ms for a, b in wired) / 1000
        irq = sum(b.usb_irq - a.usb_irq for a, b in wired)
        rx = sum(b.rx - a.rx for a, b in wired)
        tx = sum(b.tx - a.tx for a, b in wired)
        lines.append(f"За {secs:.1f} с сопоставимых USB-интервалов — {irq} прерываний, "
                     f"сеть usb0 приняла {rx} и передала {tx} байт. Трафик ACM в эти байты не входит.")
    tests = sorted({x.trial for x in rows if x.phase in ("first", "open", "last")})
    if not tests:
        lines.append("Полного сравнения режимов пока нет.")
    for trial in tests:
        run = [r for r in rows if r.trial == trial]
        valid = not any(r.guard_error or r.abort for r in run)
        start = next(r for r in run if r.phase in ("first", "open", "last"))
        lines.append(f"Сравнение с {start.ms / 1000:.1f} с.")
        selected = set()
        for phase in ("first", "open", "last"):
            seg = [(a, b) for a, b in pairs if a.phase == phase and a.trial == trial
                   and a.role == "none" and a.detected == 0 and
                   ((phase == "open" and not a.held and min(a.effective, b.effective) >= 1500) or
                    (phase != "open" and a.held == a.effective == b.effective == 350))]
            if not seg:
                valid = False
                lines.append(f"  {phase} — нет сопоставимой пары снимков.")
                continue
            selected.update((a.changes, a.cpus) for a, b in seg)
            delta = sum(b.usage - a.usage for a, b in seg)
            us = sum(b.time - a.time for a, b in seg)
            lines.append(f"  {phase} — {seg[0][0].ms/1000:.1f}–{seg[-1][1].ms/1000:.1f} с, "
                         f"входов CPU в state3 за учтённые интервалы {delta}, суммарно {us} мкс.")
            if phase == "open" and not delta:
                lines.append("  При снятом ограничении state3 не наблюдалось. Влияние этого режима не установлено.")
            if phase != "open" and delta:
                lines.append("  При действующем ограничении счётчик вырос. Проверьте разметку состояний и источник наблюдений.")
                valid = False
        if len(selected) != 1 or not valid:
            lines.append("  Сравнение неполное или условия менялись. Причинный вывод делать нельзя.")
    lines.append("Сопоставьте время с видео. Показания SoC не измеряют температуру разъёма или аккумулятора.")
    return lines


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    args = parser.parse_args()
    try:
        with args.log.open("rb") as f:
            data = f.read(4 * 1024 * 1024 + 1)
    except OSError:
        parser.error("Не удалось прочитать файл.")
    if len(data) > 4 * 1024 * 1024:
        parser.error("Файл больше 4 МиБ.")
    rows = [s for line in data.decode("utf-8", "replace").splitlines() if (s := sample(line.strip()))]
    if any(a.ms > b.ms for a, b in zip(rows, rows[1:])):
        parser.error("Время идёт назад. Передавайте один вывод phone history за раз.")
    print("\n".join(describe(rows)))
    return int(not rows)


if __name__ == "__main__":
    sys.exit(main())
