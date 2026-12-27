#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# Arch Linux host. The address and link changes require CAP_NET_ADMIN.
set -euo pipefail
export LC_ALL=C
readonly sys=/sys ip=/usr/bin/ip mac=02:42:4c:80:00:01 host=192.168.77.1/30

fail() { printf '%s\n' "$*" >&2; exit 1; }
usage() { printf '%s\n' 'arch-link.sh [show|up|down] [INTERFACE]'; }

matches_phone() {
    [[ $1 =~ ^[[:alnum:]_][[:alnum:]_.-]{0,14}$ ]] || return 1
    local path="$sys/class/net/$1" usb="$sys/bus/usb"
    [[ -L $path && -r $path/address && $(<"$path/address") == "$mac" &&
       $path/device/../subsystem -ef $usb &&
       $(<"$path/device/../idVendor") == 1d6b &&
       $(<"$path/device/../idProduct") == 0104 &&
       $(<"$path/device/../serial") == BL8000LINUX &&
       ( $path/device/driver -ef $usb/drivers/cdc_ncm ||
         $path/device/driver -ef $usb/drivers/cdc_ether ) ]]
}

overlaps_link() {
    local a b c d bits
    [[ $1 =~ ^([0-9]{1,3}\.){3}[0-9]{1,3}/[0-9]{1,2}$ ]] ||
        fail "Не удалось разобрать адрес $1."
    IFS=./ read -r a b c d bits <<< "$1"
    # Compare the common prefix with 192.168.77.0/30, also for wider LANs.
    (( bits <= 30 )) || bits=30
    (( ((a << 24 | b << 16 | c << 8 | d) ^ 0xc0a84d00) >> (32 - bits) == 0 ))
}

action=${1-show}
case $action in
    -h|--help) usage; exit 0 ;;
    show|up|down) ;;
    *) usage >&2; exit 2 ;;
esac
(( $# <= 2 )) || { usage >&2; exit 2; }

if (( $# == 2 )); then
    iface=$2
    matches_phone "$iface" || fail 'Ожидается имя USB-интерфейса BL8000 с нужным MAC и драйвером.'
else
    found=()
    for path in "$sys"/class/net/*; do
        if matches_phone "${path##*/}"; then found+=("${path##*/}"); fi
    done
    case ${#found[@]} in
        0) fail "Нет USB-интерфейса cdc_ncm или cdc_ether с MAC $mac." ;;
        1) iface=${found[0]} ;;
        *) fail "Укажите интерфейс явно. Найдены ${found[*]}" ;;
    esac
fi

if [[ $action != show ]]; then
    addresses=$("$ip" -o -4 address show)
    assigned=no
    while read -r _ dev family cidr _; do
        [[ $family == inet ]] || continue
        if [[ $dev == "$iface" && $cidr == "$host" ]]; then
            assigned=yes
        elif [[ $dev == "$iface" || $action == up ]] && overlaps_link "$cidr"; then
            fail "Конфликт сети BL8000. На $dev уже есть $cidr."
        fi
    done <<< "$addresses"
    matches_phone "$iface" || fail 'USB-интерфейс изменился.'
    if [[ $action == up ]]; then
        "$ip" link set dev "$iface" up
        if [[ $assigned == no ]]; then
            matches_phone "$iface" || fail 'USB-интерфейс изменился.'
            "$ip" -4 address add "$host" dev "$iface"
        fi
    elif [[ $assigned == yes ]]; then
        "$ip" -4 address del "$host" dev "$iface"
    fi
fi

printf 'BL8000  %s  %s\n' "$iface" "$mac"
"$ip" -brief -4 address show dev "$iface"
if [[ $action == show ]]; then
    printf 'С правами администратора назначить адрес — ./arch-link.sh up %s\n' "$iface"
    printf 'Удалить только этот адрес — ./arch-link.sh down %s\n' "$iface"
fi
if [[ $action != down ]]; then
    cat <<'HELP'
Телефон 192.168.77.2/30, Arch 192.168.77.1/30.
Для 0.13.3 с ключом ПК в образе до первого ввода в ACM достаточно выполнить
python3 -I arch-phone.py ssh
Либо для обмена файлами выполните python3 -I arch-phone.py sftp
При автоматической сверке последующие ручные шаги не требуются.

Ручной способ для предыдущих выпусков и образов без открытого ключа ПК
Перед подключением передайте открытый ключ через phone authorize в ACM, затем вызовите
phone hostkey. На Arch в Bash от обычного пользователя создайте файл на одну загрузку.
Подтвердите ключ только при совпадении SHA256 с показанием из ACM.

kh=$(mktemp "${XDG_RUNTIME_DIR:-/tmp}/bl8000.XXXXXXXX")
opts=(-4 -i ~/.ssh/bl8000_lab -o IdentitiesOnly=yes -o PreferredAuthentications=publickey
      -o HostKeyAlgorithms=ssh-ed25519 -o PubkeyAcceptedAlgorithms=ssh-ed25519
      -o FingerprintHash=sha256 -o BindAddress=192.168.77.1 -o "UserKnownHostsFile=${kh:?}")
ssh  "${opts[@]}" -o StrictHostKeyChecking=ask lab@192.168.77.2
sftp "${opts[@]}" -o StrictHostKeyChecking=yes lab@192.168.77.2
HELP
fi
