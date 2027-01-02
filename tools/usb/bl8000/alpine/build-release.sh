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
only_usb2=${BL8000_ONLY_NCM_USB2:-0}
resume=${BL8000_RESUME_BUILD:-0}
if [[ $only_usb2 == 1 && ${BL8000_OVERLAY_CONTROL:-0} == 1 ]]; then
    echo 'Choose either the single USB2 image or the separate overlay comparison.' >&2
    exit 2
fi

usage() {
    echo "Usage: $0 [--power-lab | --iram standard-report factory-DEF] base-dir-or-img apk-dir output-dir [lab-ed25519.pub]" >&2
    echo 'Optional BL8000_ONLY_NCM_USB2=1 or BL8000_RESUME_BUILD=1. All profiles retain checks.' >&2
    echo 'BL8000_LAB_PUBKEY may supply the lab Ed25519 public key instead of the last argument.' >&2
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
[[ -n $3 && ! -L ${3%/} ]] || { echo 'Use a regular output directory.' >&2; exit 1; }
out=$(realpath -m -- "$3")
case "$out" in
    "$root"|"$root"/*) echo 'Choose an output path outside the source tree.' >&2; exit 1 ;;
esac
key=()
stock=()
if [[ -n ${BL8000_VENDOR_IMG:-} ]]; then
    stock=(--vendor-img "$(realpath -- "$BL8000_VENDOR_IMG")")
fi
if [[ -n ${BL8000_EEA_FIRMWARE:-} ]]; then
    if [[ -z ${BL8000_VENDOR_IMG:-} || ${#iram[@]} != 0 || ${#lab[@]} != 0 ]]; then
        echo 'Manual MD1 EEA needs the ordinary RAM profile and BL8000_VENDOR_IMG.' >&2
        exit 2
    fi
    backup=$(realpath -- "$BL8000_EEA_FIRMWARE")
    python3 -B "$src/eea_profile.py" "$backup" "$BL8000_VENDOR_IMG"
    stock+=(--eea-firmware "$backup")
fi
if [[ -n ${BL8000_FACTORY_IMAGE:-} ]]; then
    stock+=(--factory-image "$(realpath -- "$BL8000_FACTORY_IMAGE")")
else
    echo "Mali r1p0 needs BL8000_FACTORY_IMAGE for its factory WA. Other drivers remain available." >&2
fi
if (( $# == 4 )) && [[ -n ${BL8000_LAB_PUBKEY:-} ]]; then
    echo 'Supply the public key once, by argument or BL8000_LAB_PUBKEY.' >&2
    exit 2
fi
if (( $# == 4 )) || [[ -n ${BL8000_LAB_PUBKEY:-} ]]; then
    pub=$(realpath -- "${4-${BL8000_LAB_PUBKEY:-}}")
    key=(--authorized-key "$pub")
fi
[[ -d $apks && ( -d $base || -f $base ) && ( ! -e $out || $resume == 1 ) && ! -L $out ]] || {
    echo 'Check input files and select a fresh output directory.' >&2; exit 1
}
if [[ $resume == 1 ]]; then
    # Reuse only the interrupted build of this source tree and profile.
    # Never reuse an earlier release's objects, a completed output or an
    # image whose verification failed before publication.
    [[ -d $out && ! -L $out/linux && ! -L $out/lab &&
       -f $out/linux/.config && ! -L $out/linux/.config &&
       ! -e $out/SHA256SUMS && ! -L $out/SHA256SUMS &&
       -L $out/linux/source && $out/linux/source -ef $root ]] &&
       grep -Fxq "CONFIG_LOCALVERSION=\"-bl8000-$release\"" "$out/linux/.config" || {
        echo 'Resume requires an unfinished output for the same source and profile.' >&2; exit 1
    }
    for file in kernel.log userspace.log pack.log iram-profile.txt lab/phone; do
        [[ ! -L $out/$file ]] || { echo "Unexpected link in output: $file" >&2; exit 1; }
    done
fi
prefix=${CROSS_COMPILE:-aarch64-linux-gnu-}
target=${TARGET_CC:-aarch64-linux-gnu-gcc}
for cmd in clang ld.lld llvm-ar llvm-nm llvm-objcopy llvm-objdump \
           "${prefix}elfedit" "${target%% *}" make perl flex bison bc which python3 \
           sha256sum cmp mktemp ln flock; do
    command -v "$cmd" >/dev/null || { echo "Missing: $cmd" >&2; exit 1; }
done
case "$(clang --version)" in
    *"6443078 based on r383902"*"clang version 11.0.1"*) ;;
    *) echo 'Put Android Clang 11.0.1 r383902 (6443078) first on PATH.' >&2; exit 1 ;;
esac
# A prototype cannot satisfy a callback used only by an initializer.
# Keep the final vmlinux link mandatory even if this early check passes.
python3 -B "$root/scripts/bl8000/check_wifi_callbacks.py"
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
if [[ $resume == 0 ]]; then
    mkdir -- "$out"
fi
# Exclude a concurrent build without creating or replacing a lock file.
exec {build_lock}<"$out"
flock -n "$build_lock" || { echo 'Output is already in use.' >&2; exit 1; }
[[ ! -e $out/SHA256SUMS && ! -L $out/SHA256SUMS ]] || exit 1
stage=$(mktemp -d "$out/.checking.XXXXXXXX")
cleanup() {
    # This directory was created by this process. Never remove a published image.
    rm -f -- "$stage/"*.img "$stage/fixture-bl8000-ili.bin" "$stage/bl8000_ili_def.h" \
        "$stage/arch-link.sh" "$stage/arch-phone.py" "$stage/lab_ed25519.pub" "$stage/SHA256SUMS"
    rmdir -- "$stage" || :
}
trap cleanup EXIT
# Snapshot the one validated public record (without comments) for all
# profiles. A later change to the input cannot switch hosts between builds.
verify_key=(--no-authorized-key)
if (( ${#key[@]} )); then
    python3 -B - "$src" "$pub" > "$stage/lab_ed25519.pub" <<'PY'
from pathlib import Path
import sys
sys.path.insert(0, sys.argv[1])
import pack
sys.stdout.buffer.write(pack.public_key(pack.read(Path(sys.argv[2]), 8192)))
PY
    key=(--authorized-key "$stage/lab_ed25519.pub")
    verify_key=("${key[@]}")
fi
publish() {
    local from=$1 to=$2
    if [[ -e $to || -L $to ]]; then
        [[ $resume == 1 && -f $to && ! -L $to ]] && cmp -s -- "$from" "$to" || {
            echo "Refusing to replace $to. Choose a new output directory." >&2; exit 1
        }
    else
        ln -T -- "$from" "$to"
    fi
}
opts=(ARCH=arm64 O="$out/linux" LLVM=1 LLVM_IAS=1 CROSS_COMPILE="$prefix" LOCALVERSION=)
make -C "$root" "${opts[@]}" bl8000_factory_defconfig 2>&1 | tee -a "$out/kernel.log"
if (( ${#lab[@]} )); then
    "$root/scripts/config" --file "$out/linux/.config" \
        --enable USB_XHCI_HCD --enable USB_XHCI_MTK \
        --disable USB_STORAGE --disable BLK_DEV_SD \
        --enable BL8000_POWER_LAB --enable BL8000_PORT_LAB
fi
if (( ${#iram[@]} )); then
    "$root/scripts/config" --file "$out/linux/.config" \
        --disable TOUCHSCREEN_BL8000_ILI_LEGACY --disable SPI_MT65XX --disable SPI \
        --enable TOUCHSCREEN_BL8000_ILI --enable TOUCHSCREEN_BL8000_ILI_IRAM
fi
"$root/scripts/config" --file "$out/linux/.config" --set-str LOCALVERSION "-bl8000-$release"
make -C "$root" "${opts[@]}" olddefconfig 2>&1 | tee -a "$out/kernel.log"
if (( ${#iram[@]} )); then
    grep -qx 'CONFIG_TOUCHSCREEN_BL8000_ILI_IRAM=y' "$out/linux/.config"
    python3 -B "$root/scripts/bl8000/ili_profile.py" --report "$report" --firmware "$firmware" \
        --output "$stage/bl8000_ili_def.h" | tee -a "$out/iram-profile.txt"
    mkdir -p -- "$out/linux/include/generated"
    publish "$stage/bl8000_ili_def.h" "$out/linux/include/generated/bl8000_ili_def.h"
    python3 -B "$src/tests/test_iram.py" --firmware "$firmware" | tee -a "$out/iram-profile.txt"
    # Give the ordinary ramdisk tests their own temporary, verified input.
    export BL8000_ILI_FIRMWARE="$stage/fixture-bl8000-ili.bin"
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
make -C "$src" OUT="$out/lab" KERNEL_INCLUDE="$out/linux/include" \
    TARGET_CC="$target" all check 2>&1 | tee -a "$out/userspace.log"
img=$out/linux/arch/arm64/boot/Image
images=()
package_profile() {
    local mode=$1 name=BL8000-$release-$2.img
    local dest=$stage/$name
    shift 2
    python3 -B "$src/pack.py" --kernel "$img.gz" --phone "$out/lab/phone" \
        --usb "$mode" --base "$base" --apks "$apks" --out "$dest" "${key[@]}" "${pack_touch[@]}" "${stock[@]}" "$@" \
        2>&1 | tee -a "$out/pack.log"
    python3 -B "$src/check_image.py" --config "$out/linux/.config" --raw "$img" \
        --phone "$out/lab/phone" --usb "$mode" "${iram[@]}" "${lab[@]}" "${stock[@]}" "${verify_key[@]}" "$@" "$dest" \
        2>&1 | tee -a "$out/pack.log"
    images+=("$name")
}
if [[ $only_usb2 == 0 ]]; then
    for mode in ncm ecm acm; do
        package_profile "$mode" "$mode"
    done
fi
package_profile ncm ncm-usb2 --usb2-only
# Always keep the matched LK fallback, including in the two-image fast build.
if (( ! ${#iram[@]} && ! ${#lab[@]} )); then
    package_profile ncm native-ncm-usb2 --usb2-only --native
    python3 -B - "$src" "$stage/BL8000-$release-ncm-usb2.img" "$stage/BL8000-$release-native-ncm-usb2.img" <<'PY'
from pathlib import Path
import sys
sys.path.insert(0, sys.argv[1])
import pack
lk, direct = (pack.split_boot(Path(p).read_bytes()) for p in sys.argv[2:])
pack.require(lk[1:] == direct[1:] and lk[0][:64] == direct[0][:64] and
             lk[0][576:] == direct[0][576:] and
             lk[0][64:576].rstrip(b"\0") + b" bl8000.kms=native" == direct[0][64:576].rstrip(b"\0"),
             "native/LK pair must differ only by the display argument")
print("Matched LK and native kernel, DTB, initramfs and boot header")
PY
fi
if [[ ${BL8000_OVERLAY_CONTROL:-0} == 1 ]]; then
    package_profile ncm ncm-keep --keep-overlay
fi
# Only name the files actually verified by this invocation.
for name in "${images[@]}"; do
    publish "$stage/$name" "$out/$name"
done
cp "$src/arch-link.sh" "$stage/arch-link.sh"
publish "$stage/arch-link.sh" "$out/arch-link.sh"
cp "$src/arch-phone.py" "$stage/arch-phone.py"
publish "$stage/arch-phone.py" "$out/arch-phone.py"
(cd "$out" && sha256sum -- "${images[@]}" arch-link.sh arch-phone.py linux/.config lab/phone > "$stage/SHA256SUMS")
publish "$stage/SHA256SUMS" "$out/SHA256SUMS"
echo "Ready for review: $out"
