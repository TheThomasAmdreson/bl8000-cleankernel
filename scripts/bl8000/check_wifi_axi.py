#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""For the bench PC only. Compile the actual AXI helpers against memory-only mocks."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
GEN = ROOT / "drivers/net/wireless/mediatek/gen4m"


def part(source, start, end):
    a = source.index(start)
    return source[a:source.index(end, a)]


def main():
    axi = (GEN / "os/linux/hif/axi/axi.c").read_text()
    hdr = (GEN / "include/bl8000_wlan.h").read_text()
    api = (ROOT / "include/linux/soc/mediatek/mt6877-emi.h").read_text()
    soc = (GEN / "chips/soc5_0/soc5_0.c").read_text()
    regs = (GEN / "include/nic/mt66xx_reg.h").read_text()
    bus = (GEN / "include/chips/cmm_asic_connac2x.h").read_text()
    masks = (GEN / "include/chips/coda/soc5_0/wf_wfdma_host_dma0.h").read_text()
    pieces = {
        "TYPES": part(hdr, "enum bl8000_wlan_stage {", "/* Return the driver errno") +
                 part(api, "#define MT6877_WLAN_POOL_BYTES", "const struct reserved_mem *") +
                 part(axi, "#define BL_POOL_SIZE", "#define BL_TX_BYTES") +
                 part(axi, "enum bl_pool_owner {", "static DEFINE_MUTEX(axi_bind_lock)") +
                 part(axi, "static struct HIF_PREALLOC_MEM grMem;", "static struct mt66xx_chip_info *"),
        "LIFETIME": part(axi, "static int bl_pool_attach(", "static void bl_bind_buf("),
        "REGISTERS": part(bus, "#define CONN_INFRA_REMAPPING_OFFSET", "\n") + "\n" + masks + "\n" +
                     part(regs, "union WPDMA_INT_MASK {", "/* WPDMA_RST_PTR */"),
        "DMA": part(soc, "static void soc5_0SetMDRXRingPriorityInterrupt(",
                    "static void soc5_0ReadIntStatus(") +
               part(soc, "static void configIntMask(struct GLUE_INFO *prGlueInfo,\n"
                    "\t\tu_int8_t enable)\n{", "static void soc5_0_triggerInt("),
    }
    text = (HERE / "wifi-axi-model.c.in").read_text()
    for key, content in pieces.items():
        token = "/* " + key + " */"
        if text.count(token) != 1:
            raise ValueError(key)
        text = text.replace(token, content)
    with tempfile.TemporaryDirectory() as directory:
        exe = Path(directory) / "wifi-axi"
        cc = shlex.split(os.environ.get("HOSTCC", "cc"))
        subprocess.run(cc + ["-std=gnu11", "-O2", "-Wall", "-Werror", "-Wformat=2",
                             "-x", "c", "-", "-o", str(exe)],
                       cwd=directory, input=text, text=True, check=True, timeout=90)
        subprocess.run([exe], cwd=directory, check=True, timeout=15)


if __name__ == "__main__":
    main()
