#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Linux, case-sensitive filesystem. No downloads or device operations.
set -euo pipefail
export LC_ALL=C
case "${BL8000_OVERLAY_CONTROL:-0}" in
    0|1) ;;
    *) echo 'BL8000_OVERLAY_CONTROL must be 0 or 1.' >&2; exit 2 ;;
esac
case "${BL8000_ONLY_NCM_USB2:-0}" in
    0|1) ;;
    *) echo 'BL8000_ONLY_NCM_USB2 must be 0 or 1.' >&2; exit 2 ;;
esac
case "${BL8000_RESUME_BUILD:-0}" in
    0|1) ;;
    *) echo 'BL8000_RESUME_BUILD must be 0 or 1.' >&2; exit 2 ;;
esac

usage() {
    echo "Usage: $0 [--power-lab | --iram standard-report factory-DEF] base-dir-or-img apk-dir new-output-dir [lab-ed25519.pub]" >&2
    exit 2
}
release=$(sed -n 's/^#define BL8000_RELEASE "\([0-9.]*\)"$/\1/p' "$(dirname "$0")/version.h")
[[ $release =~ ^0\.[0-9]+(\.[0-9]+)?$ ]] || { echo "Invalid BL8000 release" >&2; exit 2; }
iram=()
lab=()
pack_touch=()
if [[ ${1:-} == --iram ]]; then
    (( $# == 6 || $# == 7 )) || usage
    report=$(realpath -- "$2")
    firmware=$(realpath -- "$3")
    iram=(--iram-report "$report" --iram-firmware "$firmware")
    release=$release-iram
    pack_touch=(--manual-iram)
    shift 3
elif [[ ${1:-} == --power-lab ]]; then
    release=$release-lab
    lab=(--power-lab)
    shift
fi
[[ ${1:-} != --* ]] || usage
(( $# == 3 || $# == 4 )) || usage
root=$(cd -- "$(dirname -- "$0")"/../../../.. && pwd -P)
src=$root/tools/usb/bl8000/alpine
base=$(realpath -- "$1")
apks=$(realpath -- "$2")
out=$(realpath -m -- "$3")
case "$out" in
    "$root"|"$root"/*) echo 'Choose an output path outside the source tree.' >&2; exit 1 ;;
esac
key=()
stock=()
if [[ -n ${BL8000_VENDOR_IMG:-} ]]; then
    stock=(--vendor-img "$(realpath -- "$BL8000_VENDOR_IMG")")
fi
if [[ -n ${BL8000_FACTORY_IMAGE:-} ]]; then
    stock+=(--factory-image "$(realpath -- "$BL8000_FACTORY_IMAGE")")
else
    echo "Mali r1p0 needs BL8000_FACTORY_IMAGE for its factory WA. Other drivers remain available." >&2
fi
if (( $# == 4 )); then key=(--authorized-key "$(realpath -- "$4")"); fi
[[ -d $apks && ( -d $base || -f $base ) && ( ! -e $out || ${BL8000_RESUME_BUILD:-0} == 1 ) && ! -L $out ]] || {
    echo 'Check input files and select a fresh output directory.' >&2; exit 1
}
if [[ ${BL8000_RESUME_BUILD:-0} == 1 ]]; then
    [[ -d $out && -f $out/linux/.config ]] || {
        echo 'Resume requires an existing output with a kernel .config.' >&2; exit 1
    }
fi
prefix=${CROSS_COMPILE:-aarch64-linux-gnu-}
target=${TARGET_CC:-aarch64-linux-gnu-gcc}
for cmd in clang ld.lld llvm-ar llvm-nm llvm-objcopy llvm-objdump \
           "${prefix}elfedit" "${target%% *}" make perl flex bison bc which python3; do
    command -v "$cmd" >/dev/null || { echo "Missing: $cmd" >&2; exit 1; }
done
case "$(clang --version)" in
    *"6443078 based on r383902"*"clang version 11.0.1"*) ;;
    *) echo 'Put Android Clang 11.0.1 r383902 (6443078) first on PATH.' >&2; exit 1 ;;
esac
# Reject an unrelated input, bad APKs or malformed key before compiling Linux.
python3 -B - "$src" "$base" "$apks" "$release" "${key[@]}" <<'PY'
from pathlib import Path
import sys
sys.path.insert(0, sys.argv[1])
import pack
import os
factory = os.environ.get("BL8000_FACTORY_IMAGE")
if factory:
    pack.gpu_material.payload(Path(factory).resolve(strict=True))
vendor = os.environ.get("BL8000_VENDOR_IMG")
if vendor:
    pack.stock_material.payloads(Path(vendor).resolve(strict=True))
    list(pack.station_packages.files(Path(sys.argv[3]), pack.read))
pack.donor(Path(sys.argv[2]))
list(pack.ssh_programs(Path(sys.argv[3])))
if not sys.argv[4].endswith("-iram"):
    pack.touch_payload(Path(sys.argv[2]))
if len(sys.argv) > 5:
    pack.public_key(pack.read(Path(sys.argv[6]), 8192))
PY
if [[ ${BL8000_RESUME_BUILD:-0} == 0 ]]; then
    mkdir -- "$out"
fi
opts=(ARCH=arm64 O="$out/linux" LLVM=1 LLVM_IAS=1 CROSS_COMPILE="$prefix" LOCALVERSION=)
make -C "$root" "${opts[@]}" bl8000_factory_defconfig 2>&1 | tee "$out/kernel.log"
if (( ${#lab[@]} )); then
    "$root/scripts/config" --file "$out/linux/.config" \
        --enable USB_XHCI_HCD --enable USB_XHCI_MTK \
        --disable USB_STORAGE --disable BLK_DEV_SD \
        --enable BL8000_POWER_LAB --enable BL8000_PORT_LAB \
        --set-str LOCALVERSION "-bl8000-$release"
    make -C "$root" "${opts[@]}" olddefconfig 2>&1 | tee -a "$out/kernel.log"
fi
if (( ${#iram[@]} )); then
    "$root/scripts/config" --file "$out/linux/.config" \
        --disable TOUCHSCREEN_BL8000_ILI_LEGACY --disable SPI_MT65XX --disable SPI \
        --enable TOUCHSCREEN_BL8000_ILI --enable TOUCHSCREEN_BL8000_ILI_IRAM \
        --set-str LOCALVERSION "-bl8000-$release"
    make -C "$root" "${opts[@]}" olddefconfig 2>&1 | tee -a "$out/kernel.log"
    grep -qx 'CONFIG_TOUCHSCREEN_BL8000_ILI_IRAM=y' "$out/linux/.config"
    python3 -B "$root/scripts/bl8000/ili_profile.py" --report "$report" --firmware "$firmware" \
        --output "$out/linux/include/generated/bl8000_ili_def.h" | tee "$out/iram-profile.txt"
    python3 -B "$src/tests/test_iram.py" --firmware "$firmware" | tee -a "$out/iram-profile.txt"
    # Give the ordinary ramdisk tests their own temporary, verified input.
    export BL8000_ILI_FIRMWARE="$out/fixture-bl8000-ili.bin"
    python3 -B "$src/extract-ili.py" "$firmware" "$BL8000_ILI_FIRMWARE"
fi
python3 -B - "$src" "$out/linux/.config" "$release" <<'PY'
from pathlib import Path
import sys
sys.path.insert(0, sys.argv[1])
import check_image
check_image.check_profile(Path(sys.argv[2]).read_bytes(), sys.argv[3].endswith("-iram"),
                          sys.argv[3].endswith("-lab"))
PY
make -C "$root" "${opts[@]}" -j"${JOBS:-4}" Image.gz dtbs 2>&1 | tee -a "$out/kernel.log"
export BL8000_BASE="$base" BL8000_APKS="$apks"
bench_checks=(check)
[[ ${BL8000_ONLY_NCM_USB2:-0} == 1 ]] && bench_checks=()
make -C "$src" OUT="$out/lab" TARGET_CC="$target" all "${bench_checks[@]}" 2>&1 | tee "$out/userspace.log"
img=$out/linux/arch/arm64/boot/Image
package_profile() {
    local mode=$1 dest=$out/BL8000-$release-$2.img
    shift 2
    python3 -B "$src/pack.py" --kernel "$img.gz" --phone "$out/lab/phone" \
        --usb "$mode" --base "$base" --apks "$apks" --out "$dest" "${key[@]}" "${pack_touch[@]}" "${stock[@]}" "$@"
    [[ ${BL8000_ONLY_NCM_USB2:-0} == 1 ]] && return 0
    python3 -B "$src/check_image.py" --config "$out/linux/.config" --raw "$img" \
        --phone "$out/lab/phone" --usb "$mode" "${iram[@]}" "${lab[@]}" "${stock[@]}" "$@" "$dest"
}
if [[ ${BL8000_ONLY_NCM_USB2:-0} == 1 ]]; then
    package_profile ncm ncm-usb2 --usb2-only
else
    for mode in ncm ecm acm; do
        package_profile "$mode" "$mode"
    done
    package_profile ncm ncm-usb2 --usb2-only
fi
if [[ ${BL8000_OVERLAY_CONTROL:-0} == 1 ]]; then
    package_profile ncm ncm-keep --keep-overlay
fi
cp "$src/arch-link.sh" "$out/"
(cd "$out" && sha256sum -- *.img arch-link.sh linux/.config lab/phone > SHA256SUMS)
echo "Ready for review: $out"
