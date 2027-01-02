#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Bench checks of BL8000 Gen4m startup. No firmware or device input."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
GEN = ROOT / "drivers/net/wireless/mediatek/gen4m"
WMT = ROOT / "drivers/misc/mediatek/connectivity/wmt/wifi_pwr_on.c"
STA = ROOT / "tools/usb/bl8000/alpine/wlan/station.c"


def part(text, start, end):
    offset = text.index(start)
    return text[offset:text.index(end, offset)]


def main():
    hdr = (GEN / "include/bl8000_wlan.h").read_text()
    cal = (GEN / "chips/common/pre_cal.c").read_text()
    load = (GEN / "common/wlan_lib.c").read_text()
    wmt = WMT.read_text()
    fw = (GEN / "os/linux/bl8000_fw.c").read_text()
    nic = (GEN / "nic/nic_cmd_event.c").read_text()
    axi = (GEN / "os/linux/hif/axi/axi.c").read_text()
    pieces = {
        "CAL": part(hdr, "#define BL8000_WLAN_CAL_BYTES", "/* WMT diagnostics") +
               part(cal, "static unsigned int bl_precal_size;", "int bl8000_wlan_cal_prepare("),
        "LOAD": part(load, "uint32_t wlanLoadManufactureData(", "/*----------"),
        "WMT": part(wmt, "struct wmt_attempt {", "static bool owns_device(") +
               part(wmt, "static int normalized(", "static int driver_snapshot(") +
               part(wmt, "static void begin_attempt(", "static void driver_failure(") +
               part(wmt, "static void forget_calibration(", "int mtk_wcn_wlan_reg(") +
               part(wmt, "static int validate_calibration(", "static int manual_stop("),
        "STA": part(STA.read_text(), "static int check_board(", "static int discover("),
        "FW": part(fw, "struct bl_fw_section {", "static int bl_fw_digest(") +
              part(fw, "bool bl8000_wlan_fw_region(", "void bl8000_wlan_fw_release("),
        "CAP_STATUS": part(hdr, "struct bl8000_wlan_caps {", "const char *bl8000_wlan_n9_profile("),
        "CAP": part(nic, "/* Both pinned N9 variants", "void nicEventLinkQuality("),
        "AXI": part(axi, "int hifAxiRemove(void)", "static int bl_resources("),
    }
    source = (HERE / "wifi-cal-model.c.in").read_text()
    for key, replacement in pieces.items():
        marker = f"/* {key} */"
        if source.count(marker) != 1:
            raise ValueError(key)
        source = source.replace(marker, replacement)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "wifi-cal"
        cc = shlex.split(os.environ.get("HOSTCC", "cc"))
        subprocess.run(cc + ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                             "-Wformat=2", "-x", "c", "-", "-o", str(exe)],
                       input=source, text=True, check=True)
        subprocess.run([exe], cwd=tmp, check=True, timeout=12)


if __name__ == "__main__":
    main()
