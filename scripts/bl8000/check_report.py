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
MODES = {"snapshot", "native", "gpu", "gpu-frame", "gpu-prime", "wifi", "wifi-cal", "wifi-wpa2", "wifi-wpa3", "wifi-wpa2-group-tkip", "wifi-profile", "meter", "dma", "nvdata", "ccif", "md-power", "cell"}
STEPS = set("""gpu-before wifi-before md-before power-before charge-before
             gpu-limits gpu-start gpu-info gpu-running gpu-stop gpu-final
             frame-before gpu-frame frame-after gpu-prime kms-path kms-irq kms-probe kms-bars kms-flip
             gpu-after rails-after wifi-memory-before wifi-memory-after wifi-start wifi-running wifi-stop wifi-final
             wifi-after wifi-cal wifi-caps wifi-profile wifi-client wifi-link wifi-join-before wifi-join
             md-dma md-nv md-after heat-after ccif-run
             md-power-before md-power-after cell-service""".split())
FILES = {"steps.log", "baseline.txt", "meter.txt", "meter.log", "gpt-range.log",
         "wifi-window.log", "wifi-reset.log", "wifi-tx.log", "cell-fs.log", "SHA256SUMS"}
FILES.update(k + ".log" for k in STEPS)
RUN = re.compile(r"run\.[A-Za-z0-9]{6}")
VERSION = re.compile(r"4\.19\.191-bl8000-0\.(?:13(?:\.(?:[1-9]|10|11|12))?|14|15|16)")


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
            out.append("Уровни и состояние совпали. Изменился счётчик потребителей. "
                       "При принятии уже включённой линии за один цикл это ещё не доказывает утечку.")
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


def direct_summary(mode, step):
    """Require new counters for this invocation, never a cached success."""
    gpu = mode == "gpu-prime"
    before, after = step("frame-before"), step("frame-after")
    out = report.native_summary(after)
    def stop(why):
        return out + ["СТОП. " + why], True
    def has(meta, **expected):
        return all(meta.get(k) == str(v) for k, v in expected.items())
    def valid(group):
        return report.command_ok(group)
    def value(row, key):
        return report.number(row, key)
    def advances(row, old, key, expected, exact=True):
        a, b = value(old, key), value(row, key)
        if a is None or b is None or not 0 <= a <= b < 2**64:
            return False
        return b-a == expected if exact else b-a >= expected
    if not valid(before) or not valid(after):
        return stop("Нет пары снимков основного экрана.")
    old, new = (report.fields(g, "native ") for g in (before, after))
    for sample, n in ((before, old), (after, new)):
        if not (has(n, profile="native", error=0, cleanup=0, irq=0, owner="console",
                    buffers=0, cancelled=0, failures=0, failed_at="none")
                and has(report.fields(sample, "display "), stage="active", link=0, result=0,
                        kms_front=0, kms_copies=0, kms_error=0, preview=0, first=1)):
            return stop("Проверьте профиль, ошибки, владельца экрана и счётчик копирования.")
    if not (has(new, stage="console", qualified=1) and new.get("home") in ("0", "2")
            and new.get("active") == new["home"] and old.get("home") in ("-1", new["home"])
            and new.get("hz") in ("60", "90", "120")):
        return stop("Возврат к исходному буферу не подтверждён.")
    if gpu:
        if not (has(old, qualified=1, stage="console") and (value(old,"delivered") or 0) >= 4):
            return stop("Нет предшествующего подтверждения четырёх смен кадра.")
    else:
        for key, phase in (("path","route-ok"), ("irq","irq-ok"), ("probe","qualified")):
            lines = step("kms-"+key)
            if not (valid(lines) and has(report.fields(lines, "kms_probe="), kms_probe="ok",
                    test=key, stage=phase, result=0, error=0, cleanup=0, owner="console",
                    qualified=int(key == "probe"))):
                return stop(f"Нет подтверждения этапа {key}.")
    tests = [("gpu-prime", "mali", 1)] if gpu else [("kms-bars","bars",0),("kms-flip","flip",4)]
    for name, kind, frames in tests:
        lines = step(name)
        stat = report.fields(lines, "native_test=")
        if not (valid(lines) and has(stat, native_test="ok", kind=kind, stage="console",
                                   result=0, done=frames, expected=frames, copies=0,
                                   release=0, cleanup=0) and
                0 < (value(stat, "sequence") or 0) < 2**32):
            return stop(f"Проверка {kind} не подтвердила вывод и освобождение.")
    diff = ({"probes":0, "passes":0, "shows":2, "switches":3, "delivered":1, "restores":1,
             "created":2, "freed":2} if gpu else
            {"probes":3, "passes":1, "shows":6, "switches":8, "delivered":4, "restores":2,
             "created":3, "freed":3})
    for key in ("exports","attaches","detaches","maps","unmaps","fences","cpu_reads"):
        diff[key] = (2 if key == "cpu_reads" else 1) if gpu else 0
    for key, amount in diff.items():
        if not advances(new, old, key, amount):
            return stop(f"Не подтверждено изменение счётчика {key}.")
    threshold = 2 * diff["switches"]
    if any(not advances(new, old, k, threshold, False) for k in ("vblanks", "receipt")):
        return stop("Недостаточно новых событий vblank или подтверждений вывода.")
    if not has(report.fields(after, "native_route "), route="checked", error=0, translation="identity"):
        return stop("Проверка адресации OVL не пройдена.")
    g0, g1 = (report.fields(g, "gce ") for g in (before, after))
    d0, d1 = (report.fields(g, "dsi_irq ") for g in (before, after))
    tests = 1 if gpu else 3
    if not (has(g1, gce="off", idle=1, error=0, stop_error=0, faults=0, timeouts=0)
            and advances(g1, g0, "tests", tests)
            and all(advances(g1, g0, k, tests+diff["switches"]) for k in ("submits","done"))):
        return stop("Нет полного подтверждения пакетов GCE и остановки потока.")
    if not (has(d1, source="dsi0-frame", state="off", owned=0, active=0,
                error=0, cleanup=0, stream_errors=0, timeouts=0)
            and advances(d1, d0, "callbacks", threshold, False)
            and all(advances(d1, d0, k, 1 if gpu else 4) for k in ("starts", "stops"))):
        return stop("Прерывания DSI или их отключение не подтверждены.")
    if gpu:
        r = report.fields(step("gpu-prime"), "gpu_prime=")
        if not (has(r, gpu_prime="ok", stage="verified", result=0, renderer="jm-fragment",
                    imported=1, planned=93, submitted=93, completed=93, event=1, pending=0,
                    fence=1, guards=1, detached=1, pixels=1, cleanup=0)
                and all(has(report.fields(step(k),"state="), state="off", clients=0,
                            error=0, cleanup_error=0) for k in ("gpu-after","gpu-final"))):
            return stop("Нет полного подтверждения пути Mali, проверки пикселей и выключения GPU.")
        out.append("Mali завершил 93 задания. Подтверждены общий буфер, синхронизация и смена кадра.")
    else:
        out.append("Проверены полосы, четыре смены кадра и два возврата к консоли без копирования в fbdev.")
    return out + ["Проверьте видимость кадра и консоли на основном экране."], False


def md_fs_summary(row):
    """Decoded CCCI operations only. No path, identity or file contents."""
    names = ("requests", "replies", "denied", "missing", "unsupported", "nv_write_ops",
             "protect_ops", "protect_write_ops", "nv_indexed", "nv_fetched")
    values = {name: report.number(row, name) for name in names}
    op, rc = report.number(row, "first_failed_op"), report.number(row, "first_failed_result")
    if (any(x is None or not 0 <= x < 2**64 for x in values.values())
            or any(values[k] > values["requests"] for k in names[1:8])
            or values["protect_write_ops"] > values["protect_ops"]
            or values["nv_indexed"] > 4096 or values["nv_fetched"] > values["nv_indexed"]
            or op is None or rc is None
            or not ((op == rc == 0) or (values["requests"] and -2**31 <= rc < 0 and
                                         (0x1001 <= op <= 0x1025 or op == 0xffff)))):
        return ["СТОП. Неполная или противоречивая статистика файлового обмена MD1."], True
    out = [f"Файлы MD1 · запросов {values['requests']}, ответов {values['replies']}, "
           f"не найдено {values['missing']}, отказов {values['denied']}, "
           f"неподдерживаемых {values['unsupported']}.",
           f"В индексе {values['nv_indexed']}, получено {values['nv_fetched']}. "
           f"Запросов изменения Z/V/S {values['nv_write_ops']}, "
           f"обращений X/Y {values['protect_ops']}, из них на изменение {values['protect_write_ops']}. "
           "Счётчики показывают запросы. Записи в разделы нет."]
    if op:
        code = "вне таблицы" if op == 0xffff else f"0x{op:04x}"
        out.append(f"Первый отрицательный ответ FS · {code}, код {rc}. "
                   "Отсутствие файла и конец поиска также попадают в этот счётчик.")
    if values["replies"] != values["requests"]:
        out.append("СТОП. Не на все запросы файловой службы отправлен ответ.")
        return out, True
    return out, False


def cell_summary(before, after, service, files, power):
    """One manual read of existing state. Never print arbitrary payloads."""
    out = []
    first = report.fields(before, "lk=")
    last = report.fields(after, "lk=")
    same = ("lk", "session", "stage", "state", "ready", "prepared", "grant",
            "fs", "power", "error", "cleanup", "ccif_probe", "ccif_only",
            "dma_mode", "md_profile", "eea_pack", "dma_check", "dma_error")
    if (not all(report.command_ok(lines) for lines in (before, after, service, power))
            or not first or not last or any(k not in first or first[k] != last.get(k) for k in same)
            or last.get("ccif_probe") != "0" or last.get("cleanup") != "0"):
        return ["СТОП. Сеанс MD1 изменился или сведения собраны не полностью."], True
    if files == ["fs_snapshot=none"]:
        out.append("Снимка обычного файлового процесса нет.")
    else:
        fs = report.fields(files, "fs_snapshot=")
        if len(files) != 1 or fs.get("fs_snapshot") != "last" or report.number(fs, "fs_error") is None:
            return ["СТОП. Не удалось прочитать счётчики файловой службы."], True
        detail, error = md_fs_summary(fs)
        out.append(f"Последний снимок файлового процесса · код {report.numeric(fs, 'fs_error')}. "
                   "Он может относиться к предыдущему запуску.")
        out += detail
        if error:
            return out, True
    r = report.fields(service, "radio=")
    if last["ready"] == "0":
        if (r != {"radio": "offline"} or any(last[k] != "0" for k in ("prepared", "grant", "fs", "power"))):
            return out + ["СТОП. Состояние модема и службы не согласуется."], True
        out += report.md_power_summary(power, qualified=True, boot_required=True)
        out.append("Радиослужба остановлена. Снимок не запускал модем.")
        return out, last.get("error") != "0" or any(x.startswith("СТОП.") for x in out)
    pg = report.fields(power, "md_power=")
    if (last.get("ready") != "1" or last.get("error") != "0" or last.get("lk") != "verified"
            or last.get("stage") != "ready" or last.get("hs1_missing") != "-1"
            or any(last.get(k) != "1" for k in ("probe_hs1", "probe_reply", "probe_hs2"))
            or not report.pg_fields_valid(pg, True, True) or pg.get("md_power") != "bound"
            or any(pg[k] != "1" for k in ("active", "held", "adopted", "release_sent"))
            or pg["pg_now"] != "on" or pg["now_proof"] != "on" or pg["path"] != "running"
            or any(pg[k] != "0" for k in ("first_error", "undo_error", "cleanup", "uncertain", "now_error"))
            or pg["boot_reply"] not in {"readback-0", "readback-1"}):
        return out + ["СТОП. Не подтверждены питание или этапы запуска рабочего MD1."], True
    out.append(f"Рабочий сеанс MD1 · {pg['boot_reply']}, HS1 и HS2 получены, питание включено.")
    if r == {"radio": "offline"}:
        return out + ["Служба radio ещё не подключена к транспорту."], False
    if (r.get("radio") != "attached" or r.get("session") != last["session"]
            or not 0 < (report.number(r, "session") or 0) < 2**64
            or r.get("primary") not in {"1", "2"} or r.get("ccif_only") != last["ccif_only"]):
        return out + ["СТОП. Снимок радио не относится к подтверждённому сеансу MD1."], True
    source = r.get("primary_source")
    if source is not None:
        origins = {
            "es3g": "Два канала ES3G подтвердили одну привязку.",
            "manual-one": "Привязка введена вручную, её подтвердил один канал ES3G.",
            "manual": "Привязка введена вручную, подтверждения от ES3G нет.",
        }
        if source not in origins or (source != "manual" and last["md_profile"] != "eea155"):
            return out + ["СТОП. Источник привязки SIM не соответствует профилю модема."], True
        out.append(origins[source])
    out.append(f"Основной протокол на SIM {r['primary']}. Ошибок разбора {report.numeric(r,'malformed')}, "
               f"ответов вне запроса {report.numeric(r,'stray')}.")
    for i in ("1", "2"):
        sim = report.fields(service, f"slot={i} ")
        ims = report.fields(service, f"cell_ims={i} ")
        sms = report.fields(service, f"cell_sms={i} ")
        cards = {"ready", "absent", "pin-required", "puk-required", "unavailable", "unknown"}
        if (any(row.get("slot") != i for row in (sim, ims, sms)) or sim.get("card") not in cards
                or any(report.number(sim, k) is None or not -1 <= report.number(sim, k) <= 104
                       for k in ("cs", "ps", "eps", "nr"))
                or any(ims.get(k) not in {"-1", "0", "1"}
                       for k in ("ims_reg", "ims_enabled", "vops", "voice_cap", "sms_cap"))
                or ims["ims_reg"] != sim.get("ims") or sms.get("enabled") not in {"0", "1"}):
            return out + [f"СТОП. Неполное состояние SIM {i}."], True
        out.append(f"SIM {i} · {sim['card']}, CS {sim['cs']}, PS {sim['ps']}, EPS {sim['eps']}, "
                   f"NR {sim['nr']}, вызовов RING {report.numeric(sim,'rings')}.")
        out.append(f"IMS · включение {ims['ims_enabled']}, регистрация {ims['ims_reg']}, "
                   f"VOPS {ims['vops']}, голос {ims['voice_cap']}, SMS {ims['sms_cap']}. "
                   f"Уведомлений DATA2 {report.numeric(ims,'bearer_events')}, "
                   f"подтверждений {report.numeric(ims,'bearer_confirm')}.")
        out.append(f"Обработка SMS · {sms['enabled']}, ошибок ACK {report.numeric(sms,'ack_errors')}.")
        if (report.number(ims, "bearer_error") != 0 or sms.get("failure", "0") != "0"
                or sms.get("mode_unknown", "0") != "0"):
            out.append(f"СТОП. Есть отказ обработки IMS или SMS на SIM {i}.")
    voice = report.fields(service, "voice=")
    ip = report.fields(service, "cell_data=")
    phases = {"closed", "idle", "starting", "talking", "stopping", "stopped", "failed", "unavailable"}
    if (voice.get("voice") not in phases or voice.get("local_pcm") not in {"0", "1"}
            or (voice["voice"] == "talking" and any(voice.get(k) != "1" for k in ("on_ack", "ready", "local_pcm")))
            or voice["voice"] == "failed" or voice.get("uncertain", "0") != "0"
            or voice.get("voice_error", "0") != "0" or voice.get("cleanup_error", "0") != "0"):
        out.append("СТОП. Состояние звукового тракта не подтверждено.")
    else:
        out.append(f"Речь · {voice['voice']}, местный PCM {voice['local_pcm']}.")
    if (ip.get("cell_data") not in {"idle", "ccif-only", "inactive", "configured"}
            or (ip["cell_data"] == "ccif-only") != (last["ccif_only"] == "1")
            or (ip["cell_data"] == "configured" and
                (ip.get("routes") not in {"1", "2", "3"} or ip.get("contexts") not in {"1", "2"}
                 or ip.get("slot") not in {"1", "2"}))
            or any(ip.get(k, "0") != "0" for k in ("error", "cleanup", "uncertain"))):
        out.append("СТОП. Данные не согласуются с транспортом или сеанс требует проверки.")
    else:
        out.append(f"Мобильные данные · {ip['cell_data']}, маршруты {report.numeric(ip,'routes')}.")
    out.append("Снимок кэша не подтверждает слышимость, доставку сообщения или доступ в интернет.")
    return out, any(x.startswith("СТОП.") for x in out)


def ccif_summary(lines, after, qualified=False, require_fs=False):
    probe = report.fields(lines, "ccif_test=")
    immediate = report.fields(lines, "lk=")
    state = report.fields(after, "lk=")
    off_keys = ("ready", "prepared", "fs", "grant", "power", "power_error",
                "cleanup", "ccif_probe", "ccif_only")
    idle = report.command_ok(after) and all(state.get(k) == "0" for k in off_keys)
    if not probe and idle and state.get("stage") == "idle" and state.get("failed_at") == "probe-emi":
        return ["СТОП. Ядро отклонило проверку прав памяти до запуска MD1. "
                "Владелец Linux не запрашивал питание."], True
    phase = report.known(probe, "step", {"index", "start", "handshake", "service", "ready"})
    out = [f"CCIF · этап {phase}, HS2 {report.numeric(probe,'hs2')}, "
           f"код {report.numeric(probe,'result')}, stop={report.numeric(probe,'stop')}, "
           f"released={report.numeric(probe,'released')}."]
    fs_failed = False
    if require_fs or "protect_ops" in probe:
        details, fs_failed = md_fs_summary(probe)
        out.extend(details)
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
    if qualified:
        keys += ("probe_hs1", "probe_reply", "probe_hs2", "early_sys", "sys_sent", "hif_wake_error")
        if (state.get("hif_wake_error") != "0" or
                any(state.get(k) != "1" for k in ("probe_hs1", "probe_reply", "probe_hs2")) or
                state.get("early_sys") not in {"0", "1", "2", "3"} or
                state.get("sys_sent") != state.get("early_sys")):
            return out + ["СТОП. Не подтверждены этапы CCIF, ответы SYS или возврат IRQ."], True
    if require_fs:
        keys += ("hs1_missing", "dma_mode", "sbp_source", "md_profile", "eea_pack")
        if (state.get("hs1_missing") != "-1" or state.get("dma_mode") != "none" or
                state.get("md_profile") not in {"eea155", "v151"} or
                state.get("eea_pack") not in {"0", "1"} or
                (state["md_profile"] == "eea155" and state.get("sbp_source") not in {"cxp", "nvm", "default"}) or
                (state["md_profile"] == "v151" and (state.get("sbp_source"), state["eea_pack"]) != ("none", "0"))):
            return out + ["СТОП. Не подтверждено согласование функций HS1."], True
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
    if fs_failed:
        return out, True
    out.append("CCIF · обмен HS1/HS2 и последующая остановка подтверждены. IP не включался.")
    return out, False


# This hook only consumes the bounded, cached EMI receipt. Status is
# independent of the radio state and must survive a successful WMT stop.
WIFI_MEMORY_DETAILS = {
    "none": "проверки ещё не было",
    "ok": "границы и права совпали",
    "reservation": "не подтверждён владелец резерва или его параметры",
    "provider": "нет подтверждения настройки общей области AP",
    "range": "диапазон выходит за пределы DRAM или неверно выровнен",
    "session": "потеряно подтверждение текущей привязки",
    "violation": "контроллер зарегистрировал обращение в диапазоне WLAN",
    "changed": "контрольные чтения различаются",
    "ap": "границы или права AP не совпали",
    "layout": "получена некорректная граница другой области",
    "overlap": "выделенная память пересекается с другой областью",
    "empty": "ожидаемое правило отсутствует",
    "owner": "позиция WLAN уже содержит другие границы",
    "policy": "права WLAN не совпали",
    "lock": "нет достаточного подтверждения блокировки",
    "set-high": "не подтверждена первая группа прав",
    "set-low": "не подтверждена вторая группа прав с запросом блокировки",
}
MEMORY = re.compile(
    r"wlan_emi=(idle|blocked|ready) action=(none|bind|verify) origin=(none|driver|existing) "
    r"detail=([a-z-]{1,16}) error=(0|-[1-9][0-9]{0,3}) ack=([023]) "
    r"lock=(none|visible|requested) checks=(0|[1-9][0-9]{0,9}) fault=([01])"
    r"(?: pool=(platform|driver|none) chunks=([0-5]))?")


def memory_row(rows, *, pool=False):
    if len(rows) != 2 or rows[1] != "result=ok" or not MEMORY.fullmatch(rows[0]):
        return None
    v = report.fields(rows, "wlan_emi=")
    if ("pool" in v) != pool:
        return None
    if v["detail"] not in WIFI_MEMORY_DETAILS or int(v["checks"]) > 0xffffffff:
        return None
    return v


def memory_permitted(v):
    if v["error"] != "0" or v["fault"] != "0":
        return False
    if "pool" in v:
        if v["wlan_emi"] == "idle":
            if (v["pool"], v["chunks"]) != ("none", "0"):
                return False
        elif v["pool"] not in {"platform", "driver"} or v["chunks"] != "5":
            return False
    if v["wlan_emi"] == "idle":
        return (v["origin"], v["ack"], v["action"], v["detail"], v["lock"],
                v["checks"]) == ("none", "0", "none", "none", "none", "0")
    return (v["wlan_emi"] == "ready" and v["action"] in {"bind", "verify"}
            and v["detail"] == "ok" and (
                (v["origin"] == "existing" and v["ack"] == "0" and v["lock"] == "visible")
                or (v["origin"] == "driver" and v["ack"] == "3"
                    and v["lock"] in {"requested", "visible"})))


def wifi_memory_summary(before, after, *, pool=False):
    old, new = memory_row(before, pool=pool), memory_row(after, pool=pool)
    if not new:
        return ["СТОП. Нет достоверного итогового состояния защиты памяти WLAN."]
    out = [f"EMI WLAN · {new['action']}, {new['origin']}, код {new['error']}, "
           f"ack={new['ack']}, lock={new['lock']}, checks={new['checks']}, fault={new['fault']}."]
    if pool:
        source = {"platform": "назначен платформой", "driver": "подключён драйвером",
                  "none": "нет активной привязки"}[new["pool"]]
        out.append(f"Пул AXI · {source}, блоков {new['chunks']} из 5.")
    if new["fault"] == "1":
        out.append("СТОП. Нарушение EMI в диапазоне WLAN. Источник обращения по адресу не установлен.")
    if not old or not memory_permitted(old):
        out.append("СТОП. Нет исходного состояния WLAN, допускающего запуск.")
    if new["wlan_emi"] == "idle":
        return out + ["СТОП. В этой попытке не подтверждён переход к настройке EMI."]
    if not memory_permitted(new) or new["action"] != "verify":
        reason = WIFI_MEMORY_DETAILS[new["detail"]]
        return out + [f"СТОП. Допуск памяти перед включением не подтверждён ({reason})."]
    if not old or not memory_permitted(old):
        return out
    if (int(new["checks"]) != int(old["checks"]) + 1 or
            (old["wlan_emi"] == "ready" and
             (old["origin"] != new["origin"] or old.get("pool") != new.get("pool") or
              (old["lock"] == "visible" and new["lock"] != "visible")))):
        return out + ["СТОП. Не подтверждена одна новая проверка того же пула WLAN."]
    out.append("Границы и права повторно сверены. " + (
        "Бит блокировки виден при чтении." if new["lock"] == "visible" else
        "Обе команды приняты. Отдельно прочитать бит блокировки не удалось."))
    return out


TX = re.compile(
    r"point=(published|reply|timeout|fault) seq=([0-9]{1,3}) set_query=0 port=3 "
    r"cidx=(-1|[0-9]{1,4}) didx=(-1|[0-9]{1,4}) idx=(-1|[0-9]{1,4}) "
    r"done=(-1|[01]) base_match=(-1|[01]) count_match=(-1|[01]) bus_failed=([01])")


def wifi_tx_summary(rows, attempt):
    if (not attempt or not rows or rows[0] != f"attempt={attempt}" or len(rows) > 5):
        return ["СТОП. Нет полной связи записей TX с этой попыткой WMT."]
    if len(rows) == 1:
        return ["СТОП. Не зарегистрирована публикация запросов чтения ревизии."]
    out, published, pending, answered = [], set(), None, 0
    for line in rows[1:]:
        match = TX.fullmatch(line)
        if not match:
            return out + ["СТОП. Неизвестная форма записи TX."]
        phase = match[1]
        seq, cpu, dma, idx, done, base, count, bus = map(int, match.groups()[1:])
        if (seq > 255 or max(cpu, dma, idx) >= 1024 or min(cpu, dma, idx, done) < 0
                or base != 1 or count != 1 or bus):
            return out + ["СТОП. Чтение индексов, база или размер очереди TX17 не подтверждены."]
        out.append(f"TX17 · {phase}, запрос {seq}, CIDX={cpu}, DIDX={dma}, "
                   f"дескриптор {idx}, DMADONE={done}.")
        if cpu != (idx + 1) % 1024:
            return out + ["СТОП. Индекс процессора не соответствует дескриптору."]
        if phase == "published":
            if pending or seq in published:
                return out + ["СТОП. Нарушен порядок запросов TX17."]
            published.add(seq)
            pending = seq, idx
        elif pending != (seq, idx):
            return out + ["СТОП. Событие не соответствует опубликованному запросу."]
        else:
            pending = None
            if phase == "reply":
                answered += 1
                if dma != cpu or done != 1:
                    out.append("Индексы или DMADONE на момент ответа ещё не подтверждают завершение TX.")
    if pending or len(published) != 2 or answered != 2:
        out.append(f"СТОП. Проверенных ответов на чтение ревизии через очередь получено {answered} из 2.")
    else:
        out.append("Получены оба ответа на чтение ревизии через очередь. Доступ к сети не проверялся.")
    return out


CAPS = re.compile(
    r"wlan_caps=(idle|format|required|unsupported|apply|board|ready) "
    r"attempt=([0-9]{1,10}) firmware=(none|v10|eea) profile=(none|n9|sku) "
    r"count=([0-9]{1,5}) bytes=([0-9]{1,5}) sku=([01]) phy=([01]) mac=([01]) "
    r"mismatch=([0-9]{1,5}) domain=(idle|queued|error) queued=([0-5]) "
    r"ch2=([0-9]{1,2}) ch5=([0-9]{1,2})")


def wifi_caps_summary(rows, attempt):
    if len(rows) != 2 or rows[1] != "result=ok" or not CAPS.fullmatch(rows[0]):
        return ["СТОП. Нет достоверной записи возможностей Wi-Fi для этой попытки."]
    v = report.fields(rows, "wlan_caps=")
    if (not attempt or not 0 < attempt <= 0xffffffff or
            v["attempt"] != str(attempt)):
        return ["СТОП. Показания V2 относятся к другой операции WMT."]
    count, size, mismatch, n2, n5 = (int(v[k]) for k in
                                     ("count", "bytes", "mismatch", "ch2", "ch5"))
    if (max(count, size, mismatch) > 65535 or n2 > 14 or n5 > 25):
        return ["СТОП. Показания V2 выходят за диапазон формата."]
    if v["wlan_caps"] == "idle":
        return ["СТОП. Драйвер не зафиксировал разбор события V2."]
    out = [f"Ответ V2 · {v['firmware']}, профиль {v['profile']}, элементов {count}, "
           f"байт {size}, Single SKU={v['sku']}, PHY={v['phy']}, MAC={v['mac']}."]
    if mismatch and v["profile"] != "sku":
        out.append(f"Первое расхождение с таблицей N9 на позиции {mismatch}.")
    if v["wlan_caps"] != "ready":
        reason = {
            "format": "нарушен формат события",
            "required": "нет PHY или MAC",
            "unsupported": "ответ без тега 3 не совпал с проверенным профилем N9",
            "apply": "ошибка обработчика элемента",
            "board": "не подтверждена калибровка для выбора диапазонов",
        }[v["wlan_caps"]]
        return out + [f"СТОП. Разбор V2 прерван, {reason}."]
    if (v["firmware"] not in {"v10", "eea"} or v["phy"] != "1" or v["mac"] != "1"
            or size < 16 + 8 * count or size > 0x930):
        return out + ["СТОП. Не подтверждены обязательные данные ответа V2."]
    if v["profile"] == "n9" and (count, size, mismatch, v["sku"]) == (20, 476, 0, "0"):
        expected = "5"
    elif v["profile"] == "sku" and v["sku"] == "1" and count >= 3:
        expected = "1"
    else:
        return out + ["СТОП. Признаки V2 не соответствуют выбранному протоколу."]
    out.append(f"Настройка диапазонов · в очередь принято {v['queued']} из {expected}, "
               f"каналов 2,4 ГГц — {n2}, 5 ГГц — {n5}.")
    if v["domain"] != "queued" or v["queued"] != expected or not n2 + n5:
        return out + ["СТОП. Полная постановка команд ограничений не подтверждена."]
    out.append("Очередь приняла команды. Отдельного подтверждения их применения от чипа нет.")
    return out


def wifi_attempt(step, check_only, qualified=False, window_lines=(), joining=False):
    """Correlate the receipt to one attempt with no calibration bytes in the report."""
    begin = step("wifi-before")
    before = report.fields(begin, "state=")
    mode = "check" if check_only else "start"
    entry = "wifi-cal" if check_only else "wifi-start"
    first = step(entry)
    current = report.fields(first, "state=")
    out = report.wifi_summary(first, True)
    if not check_only and window_lines:
        # r5 to r10 retained BusyBox kernel timestamps and %#x can print zero.
        window = re.fullmatch(
            r"(?:\[\s{0,12}[0-9]{1,12}\.[0-9]{1,9}\]\s+)?BL8000 Wi-Fi SW-WFDMA window: "
            r"register=(0|0x[0-9a-f]{1,8}) offset=(0x[0-9a-f]{1,6}) size=0x1908",
            window_lines[0]) if len(window_lines) == 1 else None
        if not window:
            return out + ["СТОП. Некорректная запись выбранного окна SW-WFDMA."]
        peer, offset = (int(val, 0) for val in window.groups())
        if (not offset or offset % 4 or offset > 0x780000 - 0x1908
                or offset != ((peer & 0xffffff) or 0x2bcc00)):
            return out + ["СТОП. Смещение окна команд не соответствует ответу устройства."]
        out.append(f"SW-WFDMA · смещение {offset:#x}, размер 0x1908.")
    after = report.fields(step("wifi-after"), "state=")
    if after and (not report.command_ok(first) or current.get("first_error") != "0"):
        out.append(f"После команды Wi-Fi · разрешение {report.numeric(after,'grant')}, "
                   f"питание {report.numeric(after,'power')}, очистка {report.numeric(after,'cleanup')}.")
        if after.get("state") != "off" or any(after.get(k) != "0" for k in ("grant", "power", "cleanup")):
            out.append("СТОП. Возврат ресурсов Wi-Fi не подтверждён.")
    prior = report.number(before, "attempt")
    if (not report.command_ok(begin) or before.get("state") != "off"
            or any(before.get(k) != "0" for k in ("power", "grant", "parked", "cleanup"))
            or prior is None or not 0 <= prior <= 0xffffffff):
        return out + ["СТОП. Исходное состояние Wi-Fi не подтверждено."]
    if not check_only and (not report.cal_valid(before, "check") or any(
            before.get(k) != "0" for k in ("error", "first_error", "driver_error"))):
        return out + ["СТОП. Перед включением нет успешной отдельной проверки калибровки."]
    if report.number(current, "attempt") != (prior + 1 if prior < 0xffffffff else 1):
        return out + ["СТОП. Номер операции WMT не совпал с ожидаемым."]
    if current.get("first_step") == "bind" and current.get("cal_check") == "unread":
        return out + ["СТОП. Привязка устройства завершилась до чтения калибровки."]
    keys = ("attempt", "cal_mode", "cal_check", "cal_detail", "cal_path",
            "first_step", "first_error", "first_driver", "nv_step", "nv_error")
    if qualified:
        if not report.cal_shape(before) or not report.cal_shape(current):
            return out + ["СТОП. Не установлена форма записи Wi-Fi для этой версии."]
        keys += ("cal_tail",)
    if not check_only and any(before.get(k) != current.get(k) for k in ("cal_path", "cal_tail")):
        out.append("СТОП. Вариант записи изменился между проверкой и запуском Wi-Fi.")
    names = [entry, "wifi-after"] if check_only else [
        entry, "wifi-running", "wifi-stop", "wifi-final", "wifi-after"]
    for name in names:
        lines = step(name)
        w = report.fields(lines, "state=")
        powered = name in {"wifi-start", "wifi-running"}
        if (not report.command_ok(lines) or not report.cal_valid(w, mode)
                or any(w.get(k) != current.get(k) for k in keys)
                or any(w.get(k) != "0" for k in ("parked", "cleanup", "driver_error",
                                                 "error", "first_error", "first_driver"))
                or w.get("first_step") != "none" or w.get("bound") != "1" or w.get("driver") != "1"
                or report.number(w, "reset") in (None, -115)
                or w.get("power") != str(int(powered)) or w.get("grant") != str(int(powered))
                or w.get("state") != ("on" if powered else "off")
                or (powered and w.get("registered") != "1")):
            if name != entry:
                out += report.wifi_summary(lines, True)
            return out + [f"СТОП. Не подтверждены результат и состояние WMT на шаге {name}."]
    if check_only:
        out.append("Wi-Fi · проверка записи завершена, WMT остался выключен. Радиосвязь не проверялась.")
    elif not any(line.startswith("СТОП.") for line in out):
        out.append("Wi-Fi · подтверждены включение и остановка WMT." +
                   ("" if joining else " Подключение к точке не проверялось."))
    return out


def gpt_range_summary(rows, scan):
    nv = report.fields(scan, "nv_indexed=")
    if nv.get("nv_step") != "gpt_select" or nv.get("nv_detail") != "entry_range" or not rows:
        return []
    # The 0.13.3 field collector could include older dmesg entries. Never
    # attribute an ambiguous list to a single check or reproduce raw text.
    record = ("index=0 nvdata=0 start=8 end=135 first=34 last=124960759 "
              "disk_last=124960767 extended=1")
    if rows == [record]:
        return ["В журнале есть границы, совпадающие с известной записью misc на EEA. "
                "Чтение остановлено до открытия nvdata."]
    return ["В журнале есть другие либо неоднозначные границы GPT. Автоматической подстановки адреса нет."]



# 0.13.10 station observations. Treat the report as untrusted. The
# summary must not quote an arbitrary event, interface, SSID or BSSID.
JOIN_MODES = {"wifi-wpa2": "wpa2", "wifi-wpa3": "wpa3", "wifi-wpa2-group-tkip": "wpa2-group-tkip"}
GROUP_COUNTERS = ["gtk_ccmp", "gtk_tkip", "gtk_mic", "gtk_drop"]
JOIN_COUNTERS = """open down scan scan_ok scan_err scan_done aborted bss connect
    policy infra auth_mode cipher submitted rejected search rsn_skip channel queued
    ch_event ch_bad expired grant auth auth_done auth_tx_err auth_rx external ext_tx
    ext_rx ext_reply assoc assoc_done assoc_tx_err assoc_rx media failed lost
    eapol_rx eapol_tx key key_err key_done""".split()
JOIN_WPA = """NONE OTHER INTERFACE_DISABLED INACTIVE DISCONNECTED SCANNING
    AUTHENTICATING ASSOCIATING ASSOCIATED 4WAY_HANDSHAKE GROUP_HANDSHAKE COMPLETED""".split()
JOIN_STEPS = """init board iw up spawn control cli ping profile select join status
    carrier dhcp-start lease apply verify online child""".split()
JOIN_PHASES = "off starting joining dhcp online cleanup fault".split()
JOIN_EVENTS = """scan results scan_fail not_found auth_reject assoc_reject disabled
    connected lost""".split()


def join_row(line, columns, labels=None, *, bits=(), counts=(), errors=()):
    """One exact producer schema. Reject unknown fields, duplicate keys and signs."""
    labels = labels or {}
    pairs = [word.split("=", 1) for word in line.split()]
    if (len(line) > 1024 or any(len(pair) != 2 for pair in pairs)
            or [pair[0] for pair in pairs] != columns):
        raise ValueError
    row = {}
    for key, val in pairs:
        if key in labels:
            if val not in labels[key]:
                raise ValueError
            row[key] = val
        else:
            if not re.fullmatch(r"0|-?[1-9][0-9]{0,9}", val):
                raise ValueError
            num = int(val)
            if key in errors:
                lo, hi = -4095, 1 if key == "wlan_events" else 0
            else:
                lo, hi = 0, 1 if key in bits else 65535 if key in counts else 0xffffffff
            if not lo <= num <= hi:
                raise ValueError
            row[key] = num
    return row


def join_driver(rows, attempt, security=False):
    if len(rows) != 1 or not attempt:
        raise ValueError
    columns = JOIN_COUNTERS + (GROUP_COUNTERS if security else [])
    r = join_row(rows[0], ["wlan_join", "attempt", "first", "error"] + columns,
                 {"first": columns + ["none"]}, counts=columns, errors={"error"})
    if (r["wlan_join"] != 1 or r["attempt"] != attempt
            or (r["first"] == "none") != (r["error"] == 0)
            or (r["error"] and not r[r["first"]])):
        raise ValueError
    return r


def join_client(rows, profile, attempt, security=False):
    if (profile == "wpa2-group-tkip" and not security) or len(rows) != (5 if security else 4):
        raise ValueError
    live = join_row(rows[0], "wlan profile internet up associated dhcp address subnet default dns error cleanup".split(),
                    {"wlan": JOIN_PHASES, "profile": ("none", profile), "dns": ("none", "existing", "owned")},
                    bits="internet up associated dhcp address subnet default".split(), errors=("error", "cleanup"))
    state = join_row(rows[1], ("wlan_attempt mode phase step selected up last peak samples carrier "
                              "associated dhcp lease address").split(),
                     {"mode": (profile,), "phase": JOIN_PHASES, "step": JOIN_STEPS, "last": JOIN_WPA,
                      "peak": JOIN_WPA, "lease": "none deconfig bound renew nak nolease invalid".split()},
                     bits="selected up carrier associated dhcp address".split(), counts={"samples"})
    ms = join_row(rows[2], "wlan_time_ms setup join dhcp cleanup".split())
    events = join_row(rows[3], ["wlan_events"] + JOIN_EVENTS, counts=JOIN_EVENTS, errors={"wlan_events"})
    if (state["wlan_attempt"] != attempt or live["internet"] or live["default"] or live["dns"] == "owned"
            or JOIN_WPA.index(state["last"]) > JOIN_WPA.index(state["peak"])
            or bool(state["samples"]) != (state["last"] != "NONE")
            or (state["samples"] and not state["selected"])
            or (state["carrier"] and state["peak"] != "COMPLETED")
            or (state["associated"] and not state["carrier"])
            or (state["dhcp"] and not state["associated"])
            or (state["address"] and not state["dhcp"])
            or ms["setup"] + ms["join"] + ms["dhcp"] > ms["wlan_time_ms"]
            or (not state["dhcp"] and ms["dhcp"])
            or (not events["wlan_events"] and any(events[k] for k in JOIN_EVENTS))):
        raise ValueError
    if security:
        negotiated = join_row(rows[4], ["wlan_security", "pairwise", "group"],
                              {"wlan_security": ["verified", "pending"], "pairwise": ["none", "ccmp"],
                               "group": ["none", "ccmp", "tkip"]})
        verified = negotiated["wlan_security"] == "verified"
        group = "tkip" if profile == "wpa2-group-tkip" else "ccmp"
        if (negotiated["pairwise"] != ("ccmp" if verified else "none")
                or negotiated["group"] != (group if verified else "none")
                or (verified and state["peak"] != "COMPLETED")
                or (not verified and (state["carrier"] or state["dhcp"] or live["wlan"] == "online"))):
            raise ValueError
        state["verified"] = verified
    return live, state, ms, events


def join_online(live, state, profile):
    return (live["wlan"] == "online" and live["profile"] == profile and not live["error"]
            and not live["cleanup"] and all(live[k] for k in ("up", "associated", "dhcp", "address", "subnet"))
            and state["phase"] == "online" and state["step"] == "online" and state["last"] == "COMPLETED"
            and state["lease"] in ("bound", "renew")
            and all(state[k] for k in ("selected", "up", "carrier", "associated", "dhcp", "address")))


def join_hint(p, d, ev):
    if p["mode"] == "wpa2-group-tkip" and ev["not_found"] and not d["connect"]:
        return "Клиент не выбрал запись RSN с PSK, парным CCMP и групповым TKIP. Проверьте wifi-profile."
    if p["step"] == "status":
        return "Не получен корректный ответ STATUS от локального клиента."
    if not p["selected"]:
        return "Нет подтверждения выбора профиля. Проверьте шаг запуска клиента."
    if p["dhcp"]:
        return "Запуск DHCP был. Проверьте ответ аренды и применение IPv4."
    if p["peak"] == "COMPLETED":
        return "Клиент сообщал COMPLETED. Проверьте профиль, carrier и допуск DHCP."
    if d["media"] or p["peak"] in ("4WAY_HANDSHAKE", "GROUP_HANDSHAKE", "ASSOCIATED"):
        return "Была ассоциация. Проверьте обмен EAPOL и результат установки ключей."
    if d["assoc"]:
        return "Драйвер дошёл до запроса ассоциации. Проверьте завершение передачи и ответ."
    if d["external"]:
        return "Драйвер запросил внешнюю аутентификацию SAE. Проверьте её завершение."
    if d["grant"]:
        return "Канал получен. Проверьте передачу и приём аутентификации."
    if d["channel"]:
        return "Выбрана точка. Нет принятого подтверждения канала. Проверьте очередь и ответ CNM."
    if d["submitted"]:
        return "Запрос принят драйвером. Проверьте выбор точки, ограничения канала и совместимость RSN."
    if d["connect"]:
        return "Вызов connect дошёл до драйвера. Нет подтверждения передачи запроса в AIS."
    if ev["not_found"]:
        return ("Клиент не нашёл подходящую сеть. Подтвердите видимость имени, RSN и режим точки. "
                "Нужен CCMP отдельно для группового и парного трафика. "
                "Счётчик not_found сам по себе не определяет причину.")
    return "Вызов connect в драйвере не зафиксирован. Проверьте поиск и выбор сети клиентом."


def wifi_join_summary(data, profile, attempt, security=False):
    out = []
    try:
        before = join_driver(data.get("wifi-join-before.log", []), attempt, security)
        d = join_driver(data.get("wifi-join.log", []), attempt, security)
        if any(before[key] for key in JOIN_COUNTERS + (GROUP_COUNTERS if security else [])):
            return ["СТОП. До пробы уже наблюдались события Wi-Fi. Счётчики нельзя отнести к одной пробе."]
        out.append(f"Запросы драйвера за попытку {attempt} · поиск {d['scan_done']}/{d['scan']}, "
                   f"connect {d['connect']}, приняты {d['submitted']}, выбор {d['search']}, "
                   f"запрос канала {d['channel']}, очередь {d['queued']}, ответы {d['ch_event']}, "
                   f"допуск {d['grant']}, ассоциация {d['media']}.")
        out.append(f"Аутентификация · отправка {d['auth']}, ответ {d['auth_rx']}, "
                   f"внешняя SAE {d['external']}, итог SAE {d['ext_reply']}, "
                   f"запрос ассоциации {d['assoc']}, ответ {d['assoc_rx']}. "
                   f"EAPOL RX {d['eapol_rx']}, TX {d['eapol_tx']}, "
                   f"ключи приняты {d['key']}, подтверждения N9 {d['key_done']}.")
        if d["error"]:
            out.append(f"Первое отрицательное событие {d['first']} ({d['error']}). "
                       "В одном запуске возможны повторные запросы.")
        live, p, ms, ev = join_client(data.get("wifi-client.log", []), profile, attempt, security)
        out.append(f"До очистки · {profile}, {p['phase']}, шаг {p['step']}, "
                   f"последнее состояние {p['last']}, максимальное замеченное {p['peak']}, "
                   f"carrier {p['carrier']}, DHCP {p['dhcp']}, аренда {p['lease']}, IPv4 {p['address']}.")
        out.append(f"Время в мс · запуск {ms['setup']}, подключение {ms['join']}, "
                   f"DHCP {ms['dhcp']}, очистка {ms['cleanup']}. "
                   f"Ответ владельца {live['wlan']}, код {live['error']}, очистка {live['cleanup']}.")
        if ev["wlan_events"] != 1:
            out.append("Полнота уведомлений клиента не подтверждена. Использованы снимки STATUS.")
        else:
            out.append(f"События клиента · результаты поиска {ev['results']}, "
                       f"нет подходящей сети {ev['not_found']}, отказ аутентификации {ev['auth_reject']}, "
                       f"отказ или тайм-аут ассоциации {ev['assoc_reject']}, разрыв {ev['lost']}.")
        if security:
            label = "CCMP/TKIP" if profile == "wpa2-group-tkip" else "CCMP/CCMP"
            out.append(f"Парный и групповой шифры · {label if p['verified'] else 'не подтверждены'}. "
                       f"Установка групповых ключей · CCMP {d['gtk_ccmp']}, TKIP {d['gtk_tkip']}, "
                       f"ошибки целостности {d['gtk_mic']}, отбрасывания {d['gtk_drop']}.")
            if d["gtk_mic"] or d["gtk_ccmp" if profile == "wpa2-group-tkip" else "gtk_tkip"]:
                out.append("СТОП. Ошибка целостности или несоответствие группового ключа профилю.")
        if not join_online(live, p, profile):
            if live["cleanup"] or live["wlan"] != "off":
                out.append("СТОП. Остановка клиента не подтверждена.")
            out.append("СТОП. " + join_hint(p, d, ev))
            return out
        linked, active, _, _ = join_client(data.get("wifi-link.log", []), profile, attempt, security)
        if not join_online(linked, active, profile):
            return out + ["СТОП. Повторный снимок не подтверждает активную локальную сеть."]
        required = ["open", "connect", "submitted", "grant", "media", "eapol_rx", "eapol_tx", "key"]
        if security:
            required.append("gtk_tkip" if profile == "wpa2-group-tkip" else "gtk_ccmp")
        if profile == "wpa3":
            required += ["external", "ext_reply"]
        if d["open"] != d["down"] or not all(d[k] for k in required):
            return out + ["СТОП. Клиент и этапы драйвера не согласуются. Сохраните архив."]
    except ValueError:
        return out + ["СТОП. Неполные, чужие или неподдерживаемые данные попытки соединения."]
    return out + ["Клиент дважды подтвердил локальный IPv4. Внешний интернет не проверялся."]


PROFILE_FIELDS = """wifi_profile attempt hits two five rsn group_ccmp group_tkip
    pair_ccmp psk sae pmf wpa2 wpa3 unclear""".split()


def wifi_profile_summary(data, attempt, security=False):
    """No identifiers or unvalidated strings in the summary, even on a malformed input."""
    try:
        before = join_driver(data.get("wifi-join-before.log", []), attempt, security)
        after = join_driver(data.get("wifi-join.log", []), attempt, security)
        rows = data.get("wifi-profile.log", [])
        if any(before[k] for k in JOIN_COUNTERS + (GROUP_COUNTERS if security else [])) or len(rows) != 1:
            raise ValueError
        # One owned, completed scan and no connection attempt.
        expected = {"open", "down", "scan", "scan_ok", "scan_done"}
        if (after["error"] or any(after[k] != int(k in expected) for k in JOIN_COUNTERS + (GROUP_COUNTERS if security else []) if k != "bss")):
            raise ValueError
        columns = PROFILE_FIELDS + (["mixed"] if security else [])
        p = join_row(rows[0], columns, counts=set(columns[2:]))
        if (p["wifi_profile"] != (2 if security else 1)
                or (security and p["mixed"] > min(p["group_tkip"], p["pair_ccmp"], p["psk"])) or p["attempt"] != attempt or p["hits"] > 4096
                or p["hits"] > after["bss"] or p["two"] + p["five"] > p["hits"]
                or p["rsn"] > p["two"] + p["five"] or p["rsn"] + p["unclear"] != p["hits"]
                or p["group_ccmp"] + p["group_tkip"] > p["rsn"]
                or any(p[k] > p["rsn"] for k in ("pair_ccmp", "psk", "sae", "pmf"))
                or p["wpa2"] > min(p["group_ccmp"], p["pair_ccmp"], p["psk"])
                or p["wpa3"] > min(p["group_ccmp"], p["pair_ccmp"], p["sae"], p["pmf"])):
            raise ValueError
    except ValueError:
        return ["СТОП. Нет согласованной пары снимков и результата одного пассивного поиска."]
    if not p["hits"]:
        return ["Выбранное имя не наблюдалось в этом поиске. Проверьте видимость и диапазон. "
                "Один снимок не доказывает отсутствие точки."]
    out = [f"Записей с выбранным именем {p['hits']}, в диапазоне 2,4 ГГц {p['two']}, "
           f"5 ГГц {p['five']}. Разобрано RSN {p['rsn']}, без однозначного RSN {p['unclear']}.",
           f"Групповой CCMP {p['group_ccmp']}, групповой TKIP {p['group_tkip']}, "
           f"парный CCMP {p['pair_ccmp']}, PSK {p['psk']}, SAE {p['sae']}, защита кадров {p['pmf']}."]
    if p.get("mixed"):
        out.append(f"Совместимость с ручным wpa2-group-tkip · {p['mixed']} записей. Вход не проверялся.")
    if p["group_tkip"] and not security:
        out.append("Записи с групповым TKIP не подходят клиенту 0.13.10, даже если парный CCMP доступен.")
    if p["wpa2"] or p["wpa3"]:
        out.append(f"Совпадение базовых параметров в одной записи · WPA2 {p['wpa2']}, WPA3 {p['wpa3']}. "
                   "Подключение и пароль не проверялись.")
    elif not p.get("mixed"):
        out.append("Сочетание требуемых параметров не подтверждено. Не повторяйте вход вслепую.")
    return out


def wifi_skipped(data, codes, steps, last):
    """Recognize only a *failed*, idle preflight. A missing start file by
    itself never proves the radio stayed off. Keep all active-run checks."""
    phase = last.get("last")
    if (phase not in ("gpu-limits", "wifi-preflight", "wifi-name") or last.get("result") != "1"
            or last.get("signal") != "0" or last.get("cleanup_failed") != "0"):
        return False
    needed = {"gpu-before", "wifi-before", "md-before", "power-before",
              "charge-before", "gpu-limits", "wifi-after", "heat-after"}
    if phase == "wifi-name":
        needed = {"gpu-before", "wifi-before", "wifi-after", "heat-after"}
    allowed = needed | {"wifi-memory-after", "wifi-caps"}
    if (set(codes) - allowed or any(codes.get(k) != 0 for k in needed)
            or any(codes.values()) or any(k + ".log" not in data for k in codes)
            or any(k.startswith("wifi-") and k.removesuffix(".log") not in allowed for k in data)
            or any(row.startswith("begin=wifi-start") for row in steps)):
        return False
    before = report.fields(data["wifi-before.log"], "state=")
    after = report.fields(data["wifi-after.log"], "state=")
    limits = report.fields(data.get("gpu-limits.log", []), "thermal_valid=")
    attempt = report.number(before, "attempt")
    return (before == after and before.get("state") == "off"
            and all(before.get(k) == "0" for k in ("grant", "power", "parked", "cleanup",
                                                   "first_error", "driver_error", "error", "nv_error"))
            and ((phase == "wifi-name" and report.cal_valid(before, "check"))
                 or (phase != "wifi-name" and before.get("cal_mode") in ("none", "start")))
            and attempt is not None and 0 <= attempt <= 0xffffffff
            and (phase == "wifi-name" or (limits.get("thermal_valid") == "1"
                 and limits.get("inhibit") == "0" and limits.get("error") == "0")))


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
    cell = version in {"4.19.191-bl8000-0.14", "4.19.191-bl8000-0.15", "4.19.191-bl8000-0.16"}
    if mode in ("native","gpu-prime") and version not in {"4.19.191-bl8000-0.15", "4.19.191-bl8000-0.16"}:
        raise ValueError("Эта проба дисплея поддерживается с 0.15.")
    exclusive = {"kms-path","kms-irq","kms-probe","kms-bars","kms-flip"} if mode == "native" else set()
    if mode == "gpu-prime":
        exclusive.add("gpu-prime")
    if any((key.startswith("kms-") or key == "gpu-prime") and key not in exclusive
           and (key+".log") in data for key in STEPS):
        raise ValueError("Записи прямого вывода относятся к другой проверке.")
    if mode == "cell" and not cell:
        raise ValueError("Для этого снимка требуется версия от 0.14 до 0.16.")
    if mode != "cell" and {"cell-fs.log", "cell-service.log"}.intersection(data):
        raise ValueError("Снимок радиослужбы относится к другому режиму.")
    security = cell or version in {"4.19.191-bl8000-0.13.11", "4.19.191-bl8000-0.13.12"}
    join = JOIN_MODES.get(mode)
    profile_only = mode == "wifi-profile"
    if not profile_only and "wifi-profile.log" in data:
        raise ValueError("Пассивная проверка не относится к текущему режиму.")
    if profile_only and any(n in data for n in ("wifi-client.log", "wifi-link.log")):
        raise ValueError("Неожиданный сеанс в пассивной проверке.")
    if join or profile_only:
        if not security and (version != "4.19.191-bl8000-0.13.10" or join == "wpa2-group-tkip"):
            raise ValueError("Режим проверки Wi-Fi не поддерживается этой версией.")
        mode = "wifi"
    elif any(name in data for name in ("wifi-client.log", "wifi-link.log", "wifi-join-before.log", "wifi-join.log")):
        raise ValueError("Данные подключения не относятся к этому режиму.")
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
    caps = security or version in {"4.19.191-bl8000-0.13.9", "4.19.191-bl8000-0.13.10"}
    pool = caps or version == "4.19.191-bl8000-0.13.8"
    memory = pool or version == "4.19.191-bl8000-0.13.7"
    qualified = memory or version in {"4.19.191-bl8000-0.13.5", "4.19.191-bl8000-0.13.6"}
    new = qualified or version == "4.19.191-bl8000-0.13.4"
    if not new and mode in ("wifi-cal", "md-power"):
        raise ValueError("В этой версии нет новой диагностики.")
    if mode == "snapshot":
        out += report.link_summary(base)
        if cell or version == "4.19.191-bl8000-0.13.12":
            out += report.wifi_roles_summary(base)
        if new:
            out += report.md_power_summary(base.get("modem power-status", []), qualified=qualified, boot_required=cell)
    if mode == "snapshot":
        out += report.native_summary(base.get("display", []))
    if mode in ("snapshot", "native", "gpu-frame", "gpu-prime"):
        out += report.handoff_summary(base.get("display", []))
    boot = report.fields(base.get("boot counters", []), "log_rows=")
    if mode in ("wifi", "wifi-cal", "nvdata", "ccif", "snapshot"):
        after = report.fields(steps, "ufs_after=")
        out += report.ufs_marks(after if after.get("ufs_after") == "1" else boot)
    if baseline[-1] != "end missing_sections=0":
        out.append("Исходный снимок неполный.")
        bad = True

    if (mode == "wifi" and new and (profile_only or last.get("last") != "wifi-name")
            and wifi_skipped(data, codes, steps, last)):
        if profile_only and last.get("last") == "wifi-name":
            out.append("СТОП. Не завершён ввод имени или недоступен инструмент проверки. Радио не запускалось.")
            return float(at), out, True
        out.append("СТОП. Запуск Wi-Fi остановлен до подачи питания. "
                   "Последняя операция WMT не была отдельной проверкой wifi-cal.")
        out.append("Проверка gpu-limits прошла. Условия запуска Wi-Fi проверяются после неё. "
                   "Счётчики прежнего включения к этому отказу не относятся.")
        return float(at), out, True

    def step(name):
        lines = data.get(name + ".log", [])
        return lines + (["result=ok"] if lines and codes.get(name) == 0 else [])

    expected = {
        "dma": {"md-dma", "md-after"}, "nvdata": {"md-nv", "md-after"},
        "ccif": {"ccif-run", "md-after"},
        "cell": {"md-before", "md-after", "md-power-after", "cell-service"},
        "gpu": {"gpu-start", "gpu-info", "gpu-running", "gpu-stop", "gpu-final", "gpu-after"},
        "wifi": {"wifi-start", "wifi-running", "wifi-stop", "wifi-final", "wifi-after"},
    }
    if new:
        expected["md-power"] = {"md-after", "md-power-after"}
        expected["wifi-cal"] = {"wifi-before", "wifi-cal", "wifi-after"}
        expected["wifi"].add("wifi-before")
        if caps:
            expected["wifi"].add("wifi-caps")
        if memory:
            expected["wifi"].update(("wifi-memory-before", "wifi-memory-after"))
        expected["ccif"].update(("md-power-before", "md-power-after"))
        for name in ("dma", "nvdata"):
            expected[name].add("md-power-after")
    if mode == "gpu-frame":
        if not new and version != "4.19.191-bl8000-0.13.3":
            raise ValueError("В этой версии нет экранной пробы Mali.")
        expected[mode] = expected["gpu"] | {"frame-before", "gpu-frame", "frame-after",
                                            "rails-after", "gpu-limits"}
    if mode in ("native","gpu-prime"):
        if any(k in codes and k not in exclusive for k in STEPS
               if k.startswith("kms-") or k == "gpu-prime") or "gpu-frame.log" in data:
            raise ValueError("Несогласованные команды дисплея.")
        expected[mode] = exclusive | {"frame-before","frame-after","gpu-before","wifi-before",
                                      "md-before","power-before","charge-before","gpu-limits","heat-after"}
        if mode == "gpu-prime":
            expected[mode].update(expected["gpu"] | {"rails-after"})
        elif any((key in codes or key+".log" in data) for key in expected["gpu"]):
            raise ValueError("Проба прямого вывода не запускает GPU.")
    if profile_only:
        expected["wifi"].update(("wifi-profile", "wifi-join-before", "wifi-join"))
    if join:
        expected["wifi"].update(("wifi-client", "wifi-join-before", "wifi-join"))
        if codes.get("wifi-client") == 0:
            expected["wifi"].add("wifi-link")
    required = expected.get(mode, set())
    if any(key not in codes or not data.get(key + ".log") for key in required):
        out.append("Часть шагов не выполнена или не записана.")
        bad = True
    if mode in ("native", "gpu-prime"):
        summary_lines, failed = direct_summary(mode, step)
        out += summary_lines
        bad |= failed
    if mode in ("gpu", "gpu-frame", "gpu-prime"):
        out += report.gpu_summary({"gpu": step("gpu-start"), "gpu limits": step("gpu-limits")},
                                  True, before_frame=mode != "gpu")
        info = report.fields(step("gpu-info"), "jm=")
        if not info:
            bad = True
        else:
            if (info.get("jm") == "ok" and info.get("abi") == "11.38" and
                    info.get("submit") == "disabled" and codes.get("gpu-info") == 0):
                out.append("Mali JM 11.38 ответил при опросе свойств." if mode != "gpu"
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
    elif mode in ("wifi", "wifi-cal"):
        if memory and mode == "wifi":
            out += wifi_memory_summary(step("wifi-memory-before"), step("wifi-memory-after"), pool=pool)
            start = report.fields(step("wifi-start"), "state=")
            attempt = report.number(start, "attempt")
            if caps:
                out += wifi_caps_summary(step("wifi-caps"), attempt)
            if profile_only:
                out += wifi_profile_summary(data, attempt, security)
            elif join:
                out += wifi_join_summary(data, join, attempt, security)
            tx = data.get("wifi-tx.log", [])
            if start.get("first_step") == "bind" and (report.number(start, "first_error") or 0) < 0:
                if tx != [f"attempt={attempt}"] or data.get("wifi-window.log"):
                    out.append("СТОП. Журнал обмена не согласуется с ранним отказом привязки.")
                else:
                    out.append("Очереди не запускались. Ожидание ответа не начиналось.")
            else:
                out += wifi_tx_summary(tx, attempt)
                if not data.get("wifi-window.log"):
                    out.append("СТОП. Открытие окна SW-WFDMA не зафиксировано.")
            if data.get("wifi-reset.log"):
                out.append("СТОП. До готовности станции зарегистрирован сброс.")
        if new:
            out += wifi_attempt(step, mode == "wifi-cal", qualified=qualified,
                                window_lines=data.get("wifi-window.log", []), joining=bool(join))
        else:
            out += report.wifi_summary(step("wifi-start"), True)
            out += report.wifi_summary(step("wifi-after"), True)
    elif mode == "cell":
        after = step("md-after")
        out += report.modem_summary(after, True)
        summary_rows, failed = cell_summary(step("md-before"), after, step("cell-service"),
                                             data.get("cell-fs.log", []), step("md-power-after"))
        out += summary_rows
        bad |= failed
    elif mode in ("nvdata", "dma", "ccif", "md-power"):
        power = []
        if new:
            first = None
            if mode == "ccif":
                before = report.fields(step("md-power-before"), "md_power=")
                if before.get("adopted") in {"0", "1"}:
                    first = before["adopted"] == "0"
                power += report.md_power_summary(step("md-power-before"), before=True, qualified=qualified, boot_required=cell)
            power += report.md_power_summary(step("md-power-after"), cycle=(mode == "ccif"),
                                              qualified=qualified, first=first, boot_required=cell)
            out += power
        if mode == "nvdata":
            out += report.index_summary(step("md-nv"))
            out += gpt_range_summary(data.get("gpt-range.log"), step("md-nv"))
            if new:
                index = report.fields(step("md-nv"), "nv_indexed=")
                status = report.fields(step("md-after"), "lk=")
                if ((report.number(index, "nv_indexed") or 0) < 1 or
                        any(index.get(k) != "0" for k in ("scan", "stop", "nv_fetched", "nv_error"))
                        or any(status.get(k) != "0" for k in ("power", "grant", "cleanup", "fs", "prepared"))
                        or report.fields(step("md-power-after"), "md_power=").get("md_power") != "bound"):
                    out.append("СТОП. Нет полной проверки каталога и возврата ресурсов MD1.")
        if mode == "ccif":
            if not new and version not in {"4.19.191-bl8000-0.13.1", "4.19.191-bl8000-0.13.2", "4.19.191-bl8000-0.13.3"}:
                raise ValueError("В этой версии нет ограниченной пробы CCIF.")
            ccif, error = ccif_summary(step("ccif-run"), step("md-after"), qualified=qualified, require_fs=cell)
            if not error and any(s.startswith("СТОП.") for s in power):
                ccif[-1] = "CCIF · HS2 отмечен, но завершение цикла питания не подтверждено."
                error = True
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
    bad |= any(line.startswith("СТОП.") for line in out)
    if bad:
        phase = report.known(last, "last", STEPS | {"initial", "preflight", "wifi-preflight", "wifi-name", "baseline", "meter"})
        out.append(f"Проверьте этап {phase}. Ошибка запуска и результат остановки учитываются отдельно.")
    return float(at), out, bad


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
