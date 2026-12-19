#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Linux, case-sensitive filesystem. No downloads or device operations.
set -euo pipefail
export LC_ALL=C
case "${BL8000_OVERLAY_CONTROL:-0}" in
    0|1) ;;
    *) echo 'BL8000_OVERLAY_CONTROL must be 0 or 1.' >&2; exit 2 ;;
esac

if (( $# < 3 || $# > 4 )); then
    echo "Usage: $0 base-dir-or-img apk-dir new-output-dir [lab-ed25519.pub]" >&2
    exit 2
fi
root=$(cd -- "$(dirname -- "$0")"/../../../.. && pwd -P)
src=$root/tools/usb/bl8000/alpine
base=$(realpath -- "$1")
apks=$(realpath -- "$2")
out=$(realpath -m -- "$3")
case "$out" in
    "$root"|"$root"/*) echo 'Choose an output path outside the source tree.' >&2; exit 1 ;;
esac
key=()
if (( $# == 4 )); then key=(--authorized-key "$(realpath -- "$4")"); fi
[[ -d $apks && ( -d $base || -f $base ) && ! -e $out && ! -L $out ]] || {
    echo 'Check input files and select a fresh output directory.' >&2; exit 1
}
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
python3 -B - "$src" "$base" "$apks" "${key[@]}" <<'PY'
from pathlib import Path
import sys
sys.path.insert(0, sys.argv[1])
import pack
pack.donor(Path(sys.argv[2]))
list(pack.ssh_programs(Path(sys.argv[3])))
if len(sys.argv) > 4:
    pack.public_key(pack.read(Path(sys.argv[5]), 8192))
PY
mkdir -- "$out"
opts=(ARCH=arm64 O="$out/linux" LLVM=1 LLVM_IAS=1 CROSS_COMPILE="$prefix" LOCALVERSION=)
make -C "$root" "${opts[@]}" bl8000_factory_defconfig 2>&1 | tee "$out/kernel.log"
make -C "$root" "${opts[@]}" -j"${JOBS:-4}" Image.gz dtbs 2>&1 | tee -a "$out/kernel.log"
export BL8000_BASE="$base" BL8000_APKS="$apks"
make -C "$src" OUT="$out/lab" TARGET_CC="$target" all check 2>&1 | tee "$out/userspace.log"
img=$out/linux/arch/arm64/boot/Image
package_profile() {
    local mode=$1 dest=$out/BL8000-0.4.1.1-$2.img
    shift 2
    python3 -B "$src/pack.py" --kernel "$img.gz" --phone "$out/lab/phone" \
        --usb "$mode" --base "$base" --apks "$apks" --out "$dest" "${key[@]}" "$@"
    python3 -B "$src/check_image.py" --config "$out/linux/.config" --raw "$img" \
        --phone "$out/lab/phone" --usb "$mode" "$@" "$dest"
}
for mode in ncm ecm acm; do
    package_profile "$mode" "$mode"
done
if [[ ${BL8000_OVERLAY_CONTROL:-0} == 1 ]]; then
    package_profile ncm ncm-keep --keep-overlay
fi
cp "$src/arch-link.sh" "$out/"
(cd "$out" && sha256sum -- *.img arch-link.sh linux/.config lab/phone > SHA256SUMS)
echo "Ready for review: $out"
