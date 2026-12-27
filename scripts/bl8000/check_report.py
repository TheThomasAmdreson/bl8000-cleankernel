#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Read the self-contained BL8000 phone-check archive on the bench computer."""
import argparse
from collections import defaultdict
import gzip
import hashlib
import io
from pathlib import Path
import re
import tarfile
import zlib

import bench_report as report

MAX_TAR = 32 * 1024 * 1024
MAX_FILE = 4 * 1024 * 1024
MODES = {"snapshot", "gpu", "gpu-frame", "wifi", "meter", "dma", "nvdata", "ccif"}
STEPS = set("""gpu-before wifi-before md-before power-before charge-before
             gpu-limits gpu-start gpu-info gpu-running gpu-stop gpu-final
             frame-before gpu-frame frame-after
             gpu-after rails-after wifi-start wifi-running wifi-stop wifi-final
             wifi-after md-dma md-nv md-after heat-after ccif-run""".split())
FILES = {"steps.log", "baseline.txt", "meter.txt", "meter.log", "gpt-range.log", "SHA256SUMS"}
FILES.update(k + ".log" for k in STEPS)
RUN = re.compile(r"run\.[A-Za-z0-9]{6}")
VERSION = re.compile(r"4\.19\.191-bl8000-0\.13(?:\.[123])?")


def read_groups(path):
    """Only regular, known members. No shell, external command or extraction."""
    if not path.is_file() or path.stat().st_size > MAX_TAR:
        raise ValueError("Ожидается обычный архив объёмом до 32 МиБ.")
    with gzip.open(path, "rb") as stream:
        raw = stream.read(MAX_TAR + 1)
    if len(raw) > MAX_TAR:
        raise ValueError("Архив после распаковки превышает 32 МиБ.")
    groups = defaultdict(dict)
    seen = set()
    with tarfile.open(fileobj=io.BytesIO(raw), mode="r:") as tar:
        for item in tar:
            if len(seen) >= 4096 or item.name in seen:
                raise ValueError("Повтор или слишком много файлов.")
            seen.add(item.name)
            if item.isdir() and RUN.fullmatch(item.name):
                continue
            group, _, name = item.name.partition("/")
            if (not RUN.fullmatch(group) or name not in FILES or
                    item.type not in (tarfile.REGTYPE, tarfile.AREGTYPE) or item.sparse or
                    not 0 <= item.size <= MAX_FILE):
                raise ValueError("В архиве есть неожиданный путь, тип или размер файла.")
            body = tar.extractfile(item).read()
            if len(body) != item.size:
                raise ValueError("Неполный файл.")
            groups[group][name] = body
    if not groups:
        raise ValueError("Нет папок с журналами phone-check.")
    return groups


def verified(files):
    sums = {}
    for line in files.get("SHA256SUMS", b"").decode("ascii").splitlines():
        m = re.fullmatch(r"([0-9a-f]{64})  (?:\./)?([a-z0-9.-]+)", line)
        if not m or m[2] in sums:
            raise ValueError("Ошибка формата контрольных сумм.")
        sums[m[2]] = m[1]
    if set(sums) != set(files) - {"SHA256SUMS"} or "steps.log" not in sums:
        raise ValueError("Не хватает журнала или контрольных сумм.")
    for name, digest in sums.items():
        if hashlib.sha256(files[name]).hexdigest() != digest:
            raise ValueError("Контрольная сумма не совпала.")
    return {k: v.decode("utf-8", "replace").splitlines()
            for k, v in files.items() if k != "SHA256SUMS"}


def rails(lines):
    values = {}
    for line in lines:
        match = re.fullmatch(r"(vproc2|vsram_md)\s+(enabled|disabled)\s+([0-9]{1,8})"
                             r"\s+(on|off)\s+([0-9]{1,5})\s*", line)
        if match:
            if match[1] in values:
                return {}
            values[match[1]] = match[2], int(match[3]), match[4], int(match[5])
    return values


def show_rails(before, after):
    out = []
    for title, values in (("До", before), ("После", after)):
        for name in ("vproc2", "vsram_md"):
            if name in values:
                enabled, uv, hw, users = values[name]
                out.append(f"{title} · {name} {uv} мкВ, {enabled}, аппаратно {hw}, пользователей {users}.")
    if len(before) == len(after) == 2:
        if any(before[k][:3] != after[k][:3] for k in before):
            out.append("СТОП. Уровень или состояние линий питания GPU изменились.")
        elif any(before[k][3] != after[k][3] for k in before):
            out.append("Уровни и состояние совпали. Изменился счётчик потребителей.")
        else:
            out.append("Оба наблюдаемых состояния питания совпали.")
    return out


FRAME_STEPS = set("""profile lock screen preview-node power staging plan endpoint open identity
                     version context ddk property-size properties fragment-slot tracking allocation
                     descriptors upload epoch guard submit wait event first-band download borders
                     pixels release pre-present present preview readback cleanup verified""".split())


def frame_summary(lines, before, after, final):
    result = report.fields(lines, "gpu_frame=")
    if not result:
        if any(re.fullmatch(r"actual\s+0", line) for line in before):
            return ["Проба кадра не начата. Основной экран был погашен."], True
        return ["Нет результата графической пробы. Проверьте подготовку экрана и Mali."], True
    phase = report.known(result, "stage", FRAME_STEPS)
    requested, sent, done = (report.number(result, name) for name in ("planned", "submitted", "completed"))
    out = [f"GPU · этап {phase}, код {report.numeric(result, 'result')}, "
           f"завершено {report.numeric(result, 'completed')} из {report.numeric(result,'planned')}, "
           f"событие {report.numeric(result,'event')}."]
    if result.get("pending") != "0" or result.get("cleanup") != "0":
        return out + ["СТОП. Завершение задания или освобождение ресурсов не подтверждено."], True
    if not (report.command_ok(lines) and result.get("gpu_frame") == "ok" and
            phase == "verified" and result.get("renderer") == "jm-fragment" and
            result.get("result") == "0" and requested == sent == done and
            requested is not None and 1 <= requested <= 160 and
            all(result.get(k) == "1" for k in ("event", "pixels", "guards", "shown", "released"))):
        return out + ["Выполнение и показ проверочного кадра полностью не подтверждены."], True
    slot = result.get("slots")
    old, new = (report.fields(group, "display ") for group in (before, after))
    seen = report.number(old, "shows")
    if not (all(report.command_ok(group) for group in (before, after, final)) and
            all(s.get("stage") == "active" and all(s.get(k) == "0" for k in
                ("link", "result", "kms_front", "kms_error", "preview")) for s in (old, new)) and
            seen is not None and 0 <= seen < 2**32 - 1 and report.number(new, "shows") == seen + 1 and
            slot in ("1", "4") and new.get("match") == slot == result.get("match") and
            all(report.fields(group, "planes ").get("slots") == slot for group in (before, after))):
        return out + ["СТОП. Снимки дисплея до и после не подтвердили передачу и возврат кадра."], True
    gpu = report.fields(final, "state=")
    if gpu.get("state") != "off" or any(gpu.get(k) != "0" for k in ("clients", "error", "cleanup_error")):
        return out + ["СТОП. Остановка GPU после показа не подтверждена."], True
    out.append("Mali завершил фрагментные заливки. Пиксели и видеопамять сверены, "
               "предпросмотр закрыт. Подтвердите видимость G68 и возврат консоли на панели.")
    return out, False


def ccif_summary(lines, after):
    probe = report.fields(lines, "ccif_test=")
    immediate = report.fields(lines, "lk=")
    state = report.fields(after, "lk=")
    off_keys = ("ready", "prepared", "fs", "grant", "power", "power_error",
                "cleanup", "ccif_probe", "ccif_only")
    idle = report.command_ok(after) and all(state.get(k) == "0" for k in off_keys)
    if not probe and idle and state.get("stage") == "idle" and state.get("failed_at") == "probe-emi":
        return ["СТОП. Ядро отклонило проверку прав памяти до запуска MD1. Питание выключено."], True
    phase = report.known(probe, "step", {"index", "start", "handshake", "service", "ready"})
    out = [f"CCIF · этап {phase}, HS2 {report.numeric(probe,'hs2')}, "
           f"код {report.numeric(probe,'result')}, stop={report.numeric(probe,'stop')}, "
           f"released={report.numeric(probe,'released')}."]
    if report.number(probe, "nv_error"):
        out.append(f"Индексация · {report.known(probe,'nv_step',report.INDEX_STEPS)}, "
                   f"{report.known(probe,'nv_detail',report.INDEX_DETAILS)}, "
                   f"ошибка {report.numeric(probe,'nv_error')}.")
    off = (idle and state.get("stage") == immediate.get("stage") == "stopped"
           and all(immediate.get(k) == "0" for k in off_keys))
    if not off or probe.get("stop") != "0" or probe.get("released") != "1":
        out.append("СТОП. Завершение пробы CCIF и возврат питания не подтверждены.")
        return out, True
    keys = ("session", "lk", "lk_error", "lk_dpmaif", "dma_check", "dma_error", "error", "failed_at")
    if any(state.get(k) != immediate.get(k) for k in keys):
        out.append("СТОП. Два чтения состояния после остановки CCIF расходятся.")
        return out, True
    if state.get("lk_dpmaif") != "guarded" or (state.get("dma_check"), state.get("dma_error")) not in (
            ("ok", "0"), ("emi-swlock-shape", "-95")):
        out.append("СТОП. Сверка доступных полей защиты MD1 не подтверждена.")
        return out, True
    if (not report.command_ok(lines) or probe.get("ccif_test") != "ok" or
            phase != "ready" or probe.get("hs2") != "1" or probe.get("result") != "0" or
            state.get("error") != "0" or state.get("lk") != "verified" or
            (report.number(state, "session") or 0) < 1 or state.get("failed_at") != "none" or
            state.get("lk_error") != "0" or (report.number(probe, "nv_indexed") or 0) < 1):
        out.append("Штатная остановка подтверждена. Полный обмен HS1/HS2 не подтверждён.")
        return out, True
    out.append("CCIF · обмен HS1/HS2 и последующая остановка подтверждены. IP не включался.")
    return out, False


def summary(files):
    data = verified(files)
    steps = data["steps.log"]
    if not steps or steps[0] != "BL8000 diagnostics v1":
        raise ValueError("Нет заголовка phone-check.")
    h = report.fields(steps, "kernel=")
    mode = h.get("mode")
    at = h.get("uptime_s", "")
    version = h.get("kernel", "")
    if (mode not in MODES or not VERSION.fullmatch(version)
            or not re.fullmatch(r"[0-9]{1,12}(?:\.[0-9]{1,6})?", at)):
        raise ValueError("Некорректный профиль, версия или время.")
    last = report.fields(steps, "last=")
    rc = report.number(last, "result")
    bad = bool(rc != 0 or last.get("cleanup_failed") != "0" or last.get("signal") != "0")
    out = [f"{version} · {at} с · {mode} · результат {report.numeric(last,'result')}"]
    if last.get("cleanup_failed") != "0":
        out.append("СТОП. Возврат состояния после пробы не подтверждён.")
    codes = {}
    for line in steps:
        if not line.startswith("end="):
            continue
        row = report.fields([line], "end=")
        key, code = row.get("end"), report.number(row, "rc")
        if key not in STEPS or key in codes or code is None or not 0 <= code <= 255:
            raise ValueError("Не удалось сопоставить шаг и код возврата.")
        codes[key] = code
        if code:
            out.append(f"Команда {key} завершилась с кодом {code}.")
            bad = True
    baseline = data.get("baseline.txt", [])
    if len(baseline) < 2 or baseline[1] != "kernel=" + version:
        raise ValueError("Отсутствует совместимый исходный снимок.")
    base = report.sections(baseline)
    if mode == "snapshot":
        out += report.link_summary(base)
    if mode in ("snapshot", "gpu-frame"):
        out += report.handoff_summary(base.get("display", []))
    boot = report.fields(base.get("boot counters", []), "log_rows=")
    if mode in ("wifi", "nvdata", "ccif", "snapshot"):
        after = report.fields(steps, "ufs_after=")
        out += report.ufs_marks(after if after.get("ufs_after") == "1" else boot)
    if baseline[-1] != "end missing_sections=0":
        out.append("Исходный снимок неполный.")
        bad = True

    def step(name):
        lines = data.get(name + ".log", [])
        return lines + (["result=ok"] if lines and codes.get(name) == 0 else [])

    expected = {
        "dma": {"md-dma", "md-after"}, "nvdata": {"md-nv", "md-after"},
        "ccif": {"ccif-run", "md-after"},
        "gpu": {"gpu-start", "gpu-info", "gpu-running", "gpu-stop", "gpu-final", "gpu-after"},
        "wifi": {"wifi-start", "wifi-running", "wifi-stop", "wifi-final", "wifi-after"},
    }
    if mode == "gpu-frame":
        if version != "4.19.191-bl8000-0.13.3":
            raise ValueError("В этой версии нет экранной пробы Mali.")
        expected[mode] = expected["gpu"] | {"frame-before", "gpu-frame", "frame-after",
                                            "rails-after", "gpu-limits"}
    required = expected.get(mode, set())
    if any(key not in codes or not data.get(key + ".log") for key in required):
        out.append("Часть шагов не выполнена или не записана.")
        bad = True
    if mode in ("gpu", "gpu-frame"):
        out += report.gpu_summary({"gpu": step("gpu-start"), "gpu limits": step("gpu-limits")},
                                  True, before_frame=mode == "gpu-frame")
        info = report.fields(step("gpu-info"), "jm=")
        if not info:
            bad = True
        else:
            if (info.get("jm") == "ok" and info.get("abi") == "11.38" and
                    info.get("submit") == "disabled" and codes.get("gpu-info") == 0):
                out.append("Mali JM 11.38 ответил при опросе свойств." if mode == "gpu-frame"
                           else "Mali JM 11.38 ответил. Заданий на отрисовку не отправлялось.")
            else:
                out.append("Mali JM не подтверждён. Код " + report.numeric(info, "errno") + ".")
                bad = True
        out += report.gpu_summary({"gpu": step("gpu-after")}, True)
        out += show_rails(rails(base.get("power", [])), rails(step("rails-after")))
        if mode == "gpu-frame":
            summary_lines, failed = frame_summary(step("gpu-frame"), step("frame-before"),
                                                  step("frame-after"), step("gpu-after"))
            out += summary_lines
            bad |= failed
    elif mode == "wifi":
        out += report.wifi_summary(step("wifi-start"), True)
        out += report.wifi_summary(step("wifi-after"), True)
    elif mode in ("nvdata", "dma", "ccif"):
        if mode == "nvdata":
            out += report.index_summary(step("md-nv"))
        if mode == "ccif":
            if version not in {"4.19.191-bl8000-0.13.1", "4.19.191-bl8000-0.13.2", "4.19.191-bl8000-0.13.3"}:
                raise ValueError("В этой версии нет ограниченной пробы CCIF.")
            ccif, error = ccif_summary(step("ccif-run"), step("md-after"))
            out += ccif
            bad |= error
        out += report.modem_summary(step("md-after"), True)
    elif mode == "meter":
        sample = data.get("meter.txt", [])
        if len(sample) < 2 or sample[1] != "kernel=" + version:
            out.append("Нет отдельного снимка измерителя.")
            bad = True
        else:
            meter = report.sections(sample).get("usb-meter", [])
            text, power, _ = report.meter_summary(meter, True)
            out += text
            if power is None:
                bad = True
    else:
        out += report.driver_summary(base, True)
        out += report.modem_summary(base.get("modem", []), True)
        out += show_rails(rails(base.get("power", [])), {})
    if bad:
        phase = report.known(last, "last", STEPS | {"initial", "preflight", "baseline", "meter"})
        out.append(f"Проверьте этап {phase}. Ошибка запуска и результат остановки учитываются отдельно.")
    return float(at), out, bad or any(line.startswith("СТОП.") for line in out)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    args = parser.parse_args()
    try:
        groups = read_groups(args.archive)
    except (OSError, ValueError, tarfile.TarError, EOFError, zlib.error):
        parser.error("Не удалось прочитать архив phone-check. Проверьте формат и SHA-256.")
    failed = False
    results = []
    for name, files in groups.items():
        try:
            at, lines, bad = summary(files)
        except (ValueError, KeyError, UnicodeError, IndexError):
            print(f"{name} · набор неполный или данные повреждены.")
            failed = True
            continue
        results.append((at, name, lines))
        failed |= bad
    for _, name, lines in sorted(results):
        print("\n" + name)
        print("\n".join(lines))
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
