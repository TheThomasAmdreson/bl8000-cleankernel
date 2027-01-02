#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Local Arch console for the dedicated BL8000 0.16 USB cable. Standard library only."""
import argparse
import array
from contextlib import contextmanager
import base64
import binascii
from dataclasses import dataclass
import fcntl
import hashlib
import ipaddress
import json
import os
from pathlib import Path
import re
import select
import signal
import stat
import subprocess
import sys
import tempfile
import termios
import time

SYS = Path("/sys")
IP = "/usr/bin/ip"
SERVER = "192.168.77.2"
LOCAL = "192.168.77.1"
PREFIX = LOCAL + "/30"
NETWORK = ipaddress.ip_network(PREFIX, strict=False)
MAC = "02:42:4c:80:00:01"
PRODUCT = "BL8000 Alpine 0.16"
FRAME = b"#BL8000-HOST-1 "
PUB_PREFIX = b"\x00\x00\x00\x0bssh-ed25519\x00\x00\x00\x20"
USER = "lab@" + SERVER


class Refused(Exception):
    pass


def require(ok, why):
    if not ok:
        raise Refused(why)


@dataclass(frozen=True)
class Link:
    iface: str
    tty_name: str
    usb: Path
    bus: int
    dev: int
    ifindex: int
    tty_dev: int


def value(path):
    return path.read_text(encoding="ascii").rstrip("\n")


def discover(sysfs=SYS):
    """Both interfaces must descend from the very same composite USB device."""
    bus = (sysfs / "bus/usb").resolve(strict=True)
    possible = []
    for nic in (sysfs / "class/net").iterdir():
        if not re.fullmatch(r"[A-Za-z0-9_][A-Za-z0-9_.-]{0,14}", nic.name):
            continue
        try:
            if value(nic / "address") != MAC:
                continue
            net_if = (nic / "device").resolve(strict=True)
            usb = net_if.parent
            if ((net_if / "driver").resolve(strict=True) != bus / "drivers/cdc_ncm" or
                    (usb / "subsystem").resolve(strict=True) != bus):
                continue
            if (value(usb / "idVendor"), value(usb / "idProduct"), value(usb / "serial")) != (
                    "1d6b", "0104", "BL8000LINUX"):
                continue
            possible.append((nic, usb))
        except (FileNotFoundError, NotADirectoryError, UnicodeError):
            continue
    require(len(possible) <= 1, "Подключено несколько BL8000. Оставьте один стенд.")
    if not possible:
        return None
    nic, usb = possible[0]
    require(value(usb / "product") == PRODUCT, "Нужен образ BL8000 0.16 с NCM и новым ACM.")
    ports = []
    for port in (sysfs / "class/tty").glob("ttyACM[0-9]*"):
        if not re.fullmatch(r"ttyACM[0-9]+", port.name):
            continue
        try:
            ctl = (port / "device").resolve(strict=True)
            if ctl.parent == usb and (ctl / "driver").resolve(strict=True) == bus / "drivers/cdc_acm":
                ports.append(port)
        except FileNotFoundError:
            continue
    require(len(ports) <= 1, "Найдено несколько ACM на этом телефоне.")
    if not ports:
        return None
    major, minor = (int(x) for x in value(ports[0] / "dev").split(":"))
    return Link(nic.name, ports[0].name, usb, int(value(usb / "busnum")),
                int(value(usb / "devnum")), int(value(nic / "ifindex")), os.makedev(major, minor))


@dataclass(frozen=True)
class ConsolePort:
    tty_name: str
    usb: Path
    bus: int
    dev: int
    tty_dev: int


def discover_console(sysfs=SYS):
    """Find the maintenance port independently of IP, NCM and SSH."""
    bus = (sysfs / "bus/usb").resolve(strict=True)
    ports = []
    for port in (sysfs / "class/tty").glob("ttyACM[0-9]*"):
        if not re.fullmatch(r"ttyACM[0-9]+", port.name):
            continue
        try:
            ctl = (port / "device").resolve(strict=True)
            usb = ctl.parent
            if ((ctl / "driver").resolve(strict=True) != bus / "drivers/cdc_acm" or
                    (usb / "subsystem").resolve(strict=True) != bus or
                    (value(usb / "idVendor"), value(usb / "idProduct")) not in
                    {("1d6b", "0104"), ("0525", "a4a7")} or
                    value(usb / "serial") != "BL8000LINUX" or
                    value(usb / "product") != PRODUCT):
                continue
            major, minor = (int(x) for x in value(port / "dev").split(":"))
            ports.append(ConsolePort(port.name, usb, int(value(usb / "busnum")),
                                     int(value(usb / "devnum")), os.makedev(major, minor)))
        except (FileNotFoundError, NotADirectoryError, UnicodeError):
            continue
    require(len(ports) <= 1, "Подключено несколько ACM выпуска BL8000. Оставьте один стенд.")
    return ports[0] if ports else None


def wait_link(limit, serial_only=False):
    until = time.monotonic() + limit
    while True:
        try:
            link = discover_console() if serial_only else discover()
            if link and (Path("/dev") / link.tty_name).is_char_device():
                return link
        except FileNotFoundError:
            pass
        require(time.monotonic() < until, "Не найдена ACM нужного образа BL8000." if serial_only else
                "Нет пары NCM и ACM одного BL8000. Проверьте кабель и профиль.")
        time.sleep(0.15)


def check_link(link):
    current = discover_console() if isinstance(link, ConsolePort) else discover()
    require(link == current, "Устройство или интерфейс изменились. Подключение остановлено.")


def ip_json(*args):
    data = subprocess.check_output([IP, "-j", "-4", *args], timeout=4)
    rows = json.loads(data)
    require(isinstance(rows, list), "Не удалось прочитать состояние сети Arch.")
    return rows


def addresses(rows, link):
    """Refuse other interfaces and any unrelated network on the point-to-point link."""
    assigned = up = False
    for nic in rows:
        ours = nic["ifname"] == link.iface
        if ours:
            require(nic["ifindex"] == link.ifindex, "Сетевой интерфейс заменён.")
            up = "UP" in nic["flags"]
        for addr in nic.get("addr_info", []):
            if addr.get("family") != "inet":
                continue
            ip = ipaddress.ip_interface(f"{addr['local']}/{addr['prefixlen']}")
            if ours and str(ip) == PREFIX and not addr.get("peer"):
                require(not assigned, "Повтор адреса стенда.")
                assigned = True
            else:
                require(not ours and not ip.network.overlaps(NETWORK),
                        "Конфликт IPv4 на интерфейсе или в сети стенда. Адреса не заменяются.")
    return assigned, up


def setup_address(link, allow):
    # A normal NetworkManager/networkd profile needs no elevated call.
    until = time.monotonic() + 2.5
    while True:
        check_link(link)
        assigned, up = addresses(ip_json("address", "show"), link)
        if assigned and up:
            break
        if time.monotonic() >= until:
            require(allow, "На Arch нужен профиль NCM или параметр --up для временного адреса.")
            # Finish any password prompt before checking the USB identity
            # again. Do not accept an interface replacement while waiting.
            subprocess.run(["/usr/bin/sudo", "-v"], check=True)
            for op in ("link", "addr"):
                check_link(link)
                assigned, up = addresses(ip_json("address", "show"), link)
                if op == "link" and not up:
                    subprocess.run(["/usr/bin/sudo", "-n", "--", IP, "link", "set", "dev",
                                    link.iface, "up"], check=True)
                if op == "addr" and not assigned:
                    subprocess.run(["/usr/bin/sudo", "-n", "--", IP, "-4", "address", "add",
                                    PREFIX, "dev", link.iface], check=True)
            break
        time.sleep(0.12)
    check_link(link)
    require(addresses(ip_json("address", "show"), link) == (True, True),
            "IPv4 на NCM не подтверждён.")
    rows = ip_json("route", "get", SERVER, "from", LOCAL)
    require(len(rows) == 1 and rows[0].get("dev") == link.iface and
            not rows[0].get("gateway") and not rows[0].get("via") and
            rows[0].get("dst") == SERVER,
            "Маршрут к телефону не идёт напрямую через проверенный NCM.")


def decode_line(line):
    if line == FRAME + b"unpaired":
        raise Refused("В образе нет ключа этого ПК. Используйте ручной вход по инструкции.")
    if line == FRAME + b"not-ready":
        raise Refused("На телефоне ещё не готов sshd. Проверьте phone status по ACM.")
    match = re.fullmatch(re.escape(FRAME) + rb"ssh-ed25519 ([A-Za-z0-9+/]{68})", line)
    require(match is not None, "Нет ожидаемого открытого ключа. Освободите ACM до входа в оболочку.")
    encoded = match[1]
    blob = base64.b64decode(encoded, validate=True)
    require(len(blob) == 51 and blob.startswith(PUB_PREFIX) and any(blob[-32:]) and
            base64.b64encode(blob) == encoded, "Некорректный открытый ключ на ACM.")
    return encoded


def wait_console(fd, timeout):
    # f_acm publishes DSR and DCD together on gs_open, while Linux cdc_acm
    # exposes the most recent notification through TIOCMGET. A timeout by
    # itself must never become an instruction to write to an unready tty.
    signals = termios.TIOCM_DSR | termios.TIOCM_CAR
    deadline = time.monotonic() + timeout
    pins = array.array("i", [0])
    consecutive = 0
    while time.monotonic() < deadline:
        fcntl.ioctl(fd, termios.TIOCMGET, pins, True)
        consecutive = consecutive + 1 if pins[0] & signals == signals else 0
        # gs_open precedes installation of the pre-shell line delimiter.
        if consecutive >= 3:
            return
        time.sleep(0.05)
    raise Refused("ACM не подтвердила DSR и DCD. Запрос не отправлен. Проверьте ручную консоль.")


# Python's tty.setraw changed across releases. Explicitly clear ECHONL
# and software flow control even on older Arch installations. Never flush
# unread bytes on the phone port.
TRANSLATION = (termios.IGNBRK | termios.BRKINT | termios.IGNPAR | termios.PARMRK |
               termios.INPCK | termios.ISTRIP | termios.INLCR | termios.IGNCR |
               termios.ICRNL | termios.IXON | termios.IXANY | termios.IXOFF)
EDITING = (termios.ECHO | termios.ECHONL | termios.ICANON | termios.IEXTEN |
           termios.ISIG)


def verify_raw(fd):
    attrs = termios.tcgetattr(fd)
    require(not (attrs[0] & TRANSLATION or attrs[1] & termios.OPOST or attrs[3] & EDITING)
            and attrs[2] & (termios.CSIZE | termios.PARENB) == termios.CS8,
            "Терминал изменил режим. Проверьте, что порт ACM свободен.")


def raw_terminal(fd):
    mode = termios.tcgetattr(fd)
    mode[0] &= ~TRANSLATION
    mode[1] &= ~termios.OPOST
    mode[2] = (mode[2] & ~(termios.PARENB | termios.CSIZE)) | termios.CS8
    mode[3] &= ~EDITING
    mode[6][termios.VMIN] = 1
    mode[6][termios.VTIME] = 0
    termios.tcsetattr(fd, termios.TCSANOW, mode)
    verify_raw(fd)


@contextmanager
def terminal_signals():
    """Unwind both termios contexts even on external hangup/stop."""
    saved = {}
    interrupted = False

    def finish(signum, _frame):
        nonlocal interrupted
        if not interrupted:
            interrupted = True
            raise SystemExit(128 + signum)

    try:
        for sig in (signal.SIGTERM, signal.SIGHUP, signal.SIGQUIT, signal.SIGINT, signal.SIGTSTP):
            saved[sig] = signal.signal(sig, finish)
        yield
    finally:
        for sig, handler in saved.items():
            signal.signal(sig, handler)


@contextmanager
def acm_port(link, timeout):
    check_link(link)
    device = Path("/dev") / link.tty_name
    if Path("/usr/bin/fuser").is_file():
        busy = subprocess.run(["/usr/bin/fuser", "-s", str(device)], timeout=3,
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        require(busy.returncode == 1, "Устройство ACM занято или недоступно. Сначала освободите порт.")
    fd = os.open(device, os.O_NOCTTY | os.O_RDWR | os.O_CLOEXEC | os.O_NONBLOCK | os.O_NOFOLLOW)
    exclusive = False
    old = None
    try:
        st = os.fstat(fd)
        require(stat.S_ISCHR(st.st_mode) and st.st_rdev == link.tty_dev,
                "Узел ACM не совпадает с sysfs.")
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        fcntl.ioctl(fd, termios.TIOCEXCL)
        exclusive = True
        old = termios.tcgetattr(fd)
        raw_terminal(fd)
        wait_console(fd, min(10, timeout))
        check_link(link)
        yield fd
    finally:
        try:
            if old is not None:
                termios.tcsetattr(fd, termios.TCSANOW, old)
        finally:
            try:
                if exclusive:
                    fcntl.ioctl(fd, termios.TIOCNXCL)
            finally:
                os.close(fd)


def read_acm(link, timeout):
    # Never send shell input, a newline, a path or credentials via the serial console.
    # ENQ has a meaning only at the pre-shell gate. Leave a busy console alone.
    with terminal_signals(), acm_port(link, timeout) as fd:
        verify_raw(fd)
        require(not select.select([fd], [], [], 0)[0],
                "В ACM уже есть вывод. Закройте лишний терминал или используйте ручной вход.")
        require(os.write(fd, b"\x05") == 1, "Не удалось отправить ENQ.")
        deadline = time.monotonic() + timeout
        result = b""
        while b"\n" not in result:
            remaining = deadline - time.monotonic()
            require(remaining > 0 and select.select([fd], [], [], max(remaining, 0.0))[0],
                    "ACM не ответила. Для автосверки подключайтесь до первого ввода в консоль.")
            chunk = os.read(fd, 256)
            require(chunk and len(result) + len(chunk) <= 128, "Обрыв или неожиданный ответ ACM.")
            result += chunk
        require(result.count(b"\n") == 1 and result.endswith(b"\n"), "Лишний ввод на ACM.")
        encoded = decode_line(result.removesuffix(b"\n").removesuffix(b"\r"))
        check_link(link)
        return encoded


def pump_console(link, fd, keyboard, display):
    """One keyboard, one physical port. Never inject ENQ, Return or exit."""
    uplink = downlink = b""
    verify_at = 0.0
    while True:
        if time.monotonic() >= verify_at:
            check_link(link)
            verify_raw(fd)
            verify_raw(keyboard)
            verify_at = time.monotonic() + 0.5
        # A bounded buffer per direction, independent backpressure.
        readers = ([] if uplink else [keyboard]) + ([] if downlink else [fd])
        writers = ([fd] if uplink else []) + ([display] if downlink else [])
        ready, writable, _ = select.select(readers, writers, [], 0.5)
        if fd in ready:
            try:
                downlink = os.read(fd, 4096)
                require(downlink, "Телефон отключил ACM.")
            except BlockingIOError:
                pass
        if keyboard in ready:
            uplink = os.read(keyboard, 512)
            if not uplink or b"\x1d" in uplink:
                return
        if fd in writable:
            check_link(link)
            verify_raw(fd)
            verify_raw(keyboard)
            try:
                count = os.write(fd, uplink)
                require(count, "ACM перестала принимать данные.")
                uplink = uplink[count:]
            except BlockingIOError:
                pass
        if display in writable:
            count = os.write(display, downlink[:512])
            require(count, "Нет вывода в локальный терминал.")
            downlink = downlink[count:]


def console(link, timeout, keyboard=0, display=1):
    require(os.isatty(keyboard) and os.isatty(display) and
            os.fstat(keyboard).st_rdev != link.tty_dev and
            os.fstat(keyboard).st_rdev == os.fstat(display).st_rdev and
            os.tcgetpgrp(keyboard) == os.getpgrp(),
            "Нужен один активный локальный терминал без перенаправлений.")
    with terminal_signals(), acm_port(link, timeout) as fd:
        old = termios.tcgetattr(keyboard)
        print(f"Root-консоль {link.tty_name}. Для новой сессии нажмите Enter и дождитесь приглашения.",
              "Ctrl+] закрывает только терминал на ПК.", sep="\n", flush=True)
        try:
            raw_terminal(keyboard)
            pump_console(link, fd, keyboard, display)
        finally:
            # Do not deliver the rest of an interrupted paste to the Arch shell.
            try:
                termios.tcflush(keyboard, termios.TCIFLUSH)
            finally:
                termios.tcsetattr(keyboard, termios.TCSANOW, old)
    print("\nТерминал закрыт. Состояние запущенных на телефоне программ проверьте отдельно.")
    return 0


def key_record(encoded):
    return SERVER.encode() + b" ssh-ed25519 " + encoded + b"\n"


def cached_record(path):
    st = path.lstat()
    require(stat.S_ISREG(st.st_mode) and st.st_uid == os.getuid() and
            stat.S_IMODE(st.st_mode) == 0o600 and st.st_nlink == 1 and st.st_size < 192,
            "Неподходящие права или формат записи текущего подключения.")
    data = path.read_bytes()
    prefix = SERVER.encode() + b" "
    require(data.startswith(prefix) and data.endswith(b"\n"), "Ошибочный адрес стенда в записи.")
    encoded = decode_line(FRAME + data[len(prefix):-1])
    require(key_record(encoded) == data, "Лишние данные в записи подключения.")
    return encoded


def trust(link, timeout):
    # The public record can be reused for SFTP after starting the manual
    # ACM shell. A different USB enumeration or ifindex requires ACM again.
    runtime = Path(os.environ.get("XDG_RUNTIME_DIR") or f"/run/user/{os.getuid()}")
    st = runtime.lstat()
    require(runtime.is_absolute() and stat.S_ISDIR(st.st_mode) and
            st.st_uid == os.getuid() and stat.S_IMODE(st.st_mode) == 0o700,
            "Ожидается личный XDG_RUNTIME_DIR с правами 0700. Запустите от обычного пользователя.")
    directory = runtime / "bl8000-lab"
    directory.mkdir(mode=0o700, exist_ok=True)
    st = directory.lstat()
    require(stat.S_ISDIR(st.st_mode) and st.st_uid == os.getuid() and stat.S_IMODE(st.st_mode) == 0o700,
            "Некорректная папка сеанса BL8000.")
    marker = directory / f"{link.bus}-{link.dev}-{link.ifindex}-{link.usb.stat().st_ino}.host"
    check_link(link)
    try:
        return cached_record(marker)
    except FileNotFoundError:
        pass
    print("Сверяю открытый ключ по свободной ACM. Не вводите команды до ответа.", flush=True)
    record = read_acm(link, timeout)
    check_link(link)
    with tempfile.TemporaryDirectory(dir=directory) as tempdir:
        tmp = Path(tempdir) / "one"
        tmp.write_bytes(key_record(record))
        tmp.chmod(0o600)
        try:
            os.link(tmp, marker)
        except FileExistsError:
            pass
    require(cached_record(marker) == record, "Ключ изменился в рамках одного USB-подключения.")
    return record


def openssh(action, identity, hosts):
    require(action in {"ssh", "sftp"}, "Доступны только SSH и SFTP.")
    args = ["/usr/bin/" + action, "-4", "-F", "none", "-i", str(identity)]
    for option in ("IdentitiesOnly=yes", "PreferredAuthentications=publickey",
                   "PasswordAuthentication=no", "KbdInteractiveAuthentication=no",
                   "HostKeyAlgorithms=ssh-ed25519", "PubkeyAcceptedAlgorithms=ssh-ed25519",
                   "StrictHostKeyChecking=yes", "VerifyHostKeyDNS=no", "UpdateHostKeys=no",
                   "UserKnownHostsFile=" + str(hosts), "GlobalKnownHostsFile=" + str(hosts),
                   "ClearAllForwardings=yes", "ForwardAgent=no", "ForwardX11=no",
                   "ConnectTimeout=8", "BindAddress=" + LOCAL):
        args.extend(["-o", option])
    return args + [USER]


def main():
    p = argparse.ArgumentParser(description="Вход на свой BL8000 0.16 по доверенному USB-кабелю.")
    p.add_argument("action", choices=("prepare", "ssh", "sftp", "console"), nargs="?", default="ssh",
                   help="prepare запоминает открытый ключ, console открывает локальную ACM без SSH")
    p.add_argument("--identity", default="~/.ssh/bl8000_lab", type=Path,
                   help="путь для OpenSSH на компьютере, файл не передаётся на телефон")
    p.add_argument("--up", action="store_true",
                   help="если на Arch нет профиля, временно поднять интерфейс и добавить адрес через sudo ip")
    p.add_argument("--timeout", type=int, default=95, help="ожидание устройства и ACM в секундах")
    args = p.parse_args()
    require(sys.platform.startswith("linux") and os.getuid() == os.geteuid() != 0,
            "Запускайте на Arch от обычного пользователя без sudo.")
    require(1 <= args.timeout <= 300, "Допустимое ожидание от 1 до 300 секунд.")
    if args.action == "console":
        require(not args.up, "Для console не требуется настройка сети, уберите --up.")
        print("Жду ACM доверенного BL8000…", flush=True)
        return console(wait_link(args.timeout, serial_only=True), args.timeout)
    identity = args.identity.expanduser().absolute()
    if args.action != "prepare":
        require(identity.is_file(), "Укажите путь к ключу стенда на компьютере через --identity.")
    print("Жду NCM и ACM одного BL8000…", flush=True)
    link = wait_link(args.timeout)
    print(f"Телефон найден. Интерфейсы {link.iface} и {link.tty_name}.", flush=True)
    setup_address(link, args.up)
    record = trust(link, args.timeout)
    check_link(link)
    digest = hashlib.sha256(base64.b64decode(record, validate=True)).digest()
    print("Открытый ключ телефона SHA256:" + base64.b64encode(digest).decode().rstrip("="), flush=True)
    if args.action == "prepare":
        print("Ключ для этого подключения принят по ACM. Можно запустить console или sftp.")
        return 0
    with tempfile.TemporaryDirectory(prefix="bl8000-", dir="/tmp") as tmp:
        known = Path(tmp) / "known_hosts"
        known.write_bytes(key_record(record))
        known.chmod(0o600)
        # Revalidate after any waits, password prompts or USB re-enumeration.
        setup_address(link, False)
        check_link(link)
        return subprocess.run(openssh(args.action, identity, known)).returncode


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        sys.exit(130)
    except Refused as exc:
        sys.exit(f"BL8000. {exc}")
    except PermissionError:
        sys.exit("BL8000. Нет прав на ACM, файл сеанса или ключ. Проверьте локальные права, не запускайте через sudo.")
    except (OSError, termios.error, subprocess.SubprocessError, ValueError, KeyError,
            TypeError, binascii.Error, OverflowError) as exc:
        sys.exit(f"BL8000. Подключение остановлено ({type(exc).__name__}). Проверьте NCM и свободную ACM.")
