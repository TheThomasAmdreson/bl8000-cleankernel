#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the actual 4.19 UFS reset and SSUSB resource functions on host stubs."""
from pathlib import Path
import os
import re
import shlex
import subprocess
import tempfile

here = Path(__file__).resolve().parent
tree = here.parents[4]


def code(name):
    return (tree / name).read_text()


def fn(s, signature):
    start = s.index(signature)
    return s[start:s.index("\n}\n", start) + 3]


gate = code("drivers/clk/mediatek/clk-mt6877-gate.c")
reset = code("include/linux/soc/mediatek/mt6877-ufs-reset.h")
ti = code("drivers/reset/reset-ti-syscon.c")
ufs = code("drivers/scsi/ufs/ufs-mediatek.c")
ufshcd = code("drivers/scsi/ufs/ufshcd.c")
plat = code("drivers/usb/mtu3/mtu3_plat.c")
port = code("drivers/usb/mtu3/mtu3_mt6877.c")
gadget = code("drivers/usb/mtu3/mtu3_core.c")
hba = fn(ufs, "static int ufs_mtk_probe(")
assert hba.index("ufs_mtk_get_resets(") < hba.index("ufshcd_pltfrm_init(")
assert "regmap_write_bits" in fn(ti,"static int ti_syscon_reset_assert(")
assert "regmap_write_bits" in fn(ti,"static int ti_syscon_reset_deassert(")
assert 'data->force_strobe = mt6877_ufs_reset_bank(np);' in ti
rsc = fn(plat,"static int get_ssusb_rscs(")
assert rsc.index("ssusb_bl8000_phys(") < rsc.index("ssusb->num_phys = 1;") < rsc.index("devm_of_phy_get_by_index(")
assert "if (ssusb->usb2_only)" in rsc and "ssusb->u3p_dis_msk |= BIT(0);" in rsc
assert "is_u3_drd = !ssusb->usb2_only" in rsc
assert "ssusb->usb2_only && mtu->max_speed != USB_SPEED_FULL" in gadget
assert gadget.index("mtu->separate_fifos = mtu->is_u3_ip;") < gadget.index("mtu->is_u3_ip = false;")
assert 'if (!otg_sx->vbus)' in code("drivers/usb/mtu3/mtu3_dr.c")
for path in ('Documentation/bl8000/factory.dts',
             'arch/arm64/boot/dts/mediatek/bl8000/mt6877-bl8000-lk.dts'):
    dt = code(path)
    fields = re.search(r'ti,reset-bits\s*=\s*<([^>]+)>', dt)
    assert fields and [int(x,0) for x in fields[1].split()] == [
        0x130,15,0x134,15,0,0,0x1c, 0x140,7,0x144,7,0,0,0x1c,
        0x150,21,0x154,21,0,0,0x1c], path
    assert 'usb0@11201000' in dt and 'usb2-phy0@11e40000' in dt and 'usb3-phy0@11e40700' in dt
    hci = dt.split("ufshci@11270000 {", 1)[1].split("};", 1)[0]
    vemc = dt.split("ldo_vemc {", 1)[1].split("};", 1)[0]
    assert 'vcc-fixed-regulator;' in hci and 'vcc-supply = <0x4b>;' in hci
    assert 'phandle = <0x4b>;' in vemc and 'regulator-name = "vemc";' in vemc
    assert all(p not in hci for p in ("vccq-supply", "vccq2-supply", "-max-microamp"))
    assert 'vbus-supply' not in dt and 'vusb33-supply' not in dt

chunks = [fn(reset, 'static inline bool mt6877_ufs_reset_bank('),
          fn(gate, 'static void mt6877_ifrao_reset_child('),
          fn(ufs, 'static int ufs_mtk_link_resets('),
          fn(ufs, 'static int ufs_mtk_get_resets('),
          fn(ufs, 'static int ufs_mtk_hce_enable_notify('),
          fn(plat, 'static int __init bl8000_usb2_setup('),
          fn(plat, 'static bool ssusb_bl8000_phys('),
          fn(plat, 'static struct regulator *ssusb_supply('),
          fn(plat, 'static int ssusb_phy_init('),
          fn(plat, 'static int ssusb_phy_exit('),
          fn(plat, 'int ssusb_phy_power_on('),
          fn(plat, 'void ssusb_phy_power_off('),
          fn(plat, 'static int ssusb_rscs_init('),
          fn(plat, 'static void ssusb_rscs_exit('),
          fn(plat, 'void ssusb_ip_sw_reset('),
          fn(port, 'static ssize_t port_profile_show(')]
icc = [fn(ufshcd, 'static bool ufshcd_mt6877_fixed_icc('),
       fn(ufshcd, 'static u32 ufshcd_find_max_sup_active_icc_level('),
       fn(ufshcd, 'static void ufshcd_init_icc_levels(')]
for fixture, functions in (("board_resources", chunks), ("ufs_icc", icc)):
    src = (here / (fixture + '.c.in')).read_text().replace('/* FUNCTIONS */', '\n'.join(functions))
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / fixture
        subprocess.run(shlex.split(os.environ.get("HOSTCC", "cc")) +
                       ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Wformat=2", "-Werror",
                        "-Wno-unused-parameter", "-x", "c", "-", "-o", str(exe)],
                       input=src, text=True, check=True)
        subprocess.run([exe], check=True)
