#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the actual MT6877 role, HCD and resource gates without an energized port."""
import argparse
import hashlib
import os
from pathlib import Path
import re
import shlex
import struct
import subprocess
import tempfile

here = Path(__file__).resolve().parent
root = here.parents[4]
port = (root / "drivers/usb/mtu3/mtu3_mt6877.c").read_text()
ext = (root / "drivers/extcon/extcon-mtk-usb.c").read_text()
xhci = (root / "drivers/usb/host/xhci-mtk.c").read_text()
mtk = (root / "drivers/usb/mtu3/mtu3_host.c").read_text()
dr = (root / "drivers/usb/mtu3/mtu3_dr.c").read_text()
plat = (root / "drivers/usb/mtu3/mtu3_plat.c").read_text()


def fn(source, signature):
    i = source.index(signature)
    return source[i:source.index("\n}\n",i)+3]


def calls(image):
    data = image.read_bytes()
    assert hashlib.sha256(data).hexdigest() == "d3e99b245c0bf891e009d77b1ff56816b5f0f5f2abb33f5432ab4df801059c35"
    def ins(addr):
        return struct.unpack_from("<I", data, addr)[0]
    def target(pc):
        op=ins(pc)
        assert op >> 26 == 0x25, hex(pc)
        return pc + (((op & 0x3ffffff) ^ (1<<25)) - (1<<25))*4
    # Names and offsets refer to BL8000 Image, not the common tree.
    assert target(0xc2d92c)==0xc25084
    assert target(0xc25398)==0xc25084
    assert target(0xc2d9e0)==0xc2da3c
    assert target(0xc2d878)==0xc22880
    assert target(0xc23680)==0xc25194  # ssusb_host_disable
    assert target(0xc236bc)==target(0xc237f0)==0xc24ff4
    assert target(0xc23708)==target(0xc237e4)==0x6bbc
    assert target(0xc23838)==0xc25084
    assert target(0x979e8)==0x982f8
    assert target(0x98a4c)==0xc4acf0
    assert target(0x97ec0)==0xc4ad90
    assert target(0x97c48)==target(0x97c90)
    assert target(0x97e90)==target(0x97ea8)==target(0x97ca0)
    assert ins(0x97bf4) == 0x52827108  # 5000 ns IMOD
    assert ins(0x97a3c) == ins(0x97a98) == 0x12800001  # 32-bit DMA
    assert ins(0xc2d948)==0x52800041 and ins(0xc2d9d0)==0x52800021
    print("Factory xHCI/MTU3: clocks, initial DMA mask, IMOD, dual HCD, teardown and sleep calls verified.")


if __name__=="__main__":
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--image",type=Path)
    args=ap.parse_args()
    if args.image:
        calls(args.image)
    for path in ["Documentation/bl8000/factory.dts",
                 "arch/arm64/boot/dts/mediatek/bl8000/mt6877-bl8000-lk.dts"]:
        dt=(root/path).read_text()
        h=dt.split("xhci0@11200000 {",1)[1].split("};",1)[0]
        for key,values in (("reg",[0,0x11200000,0,0x1000]),("interrupts",[0,129,4]),("clocks",[0x45,51])):
            m=re.search(r"\b"+key+r"\s*=\s*<([^>]+)>",h)
            assert [int(x,0) for x in m[1].split()]==values
        assert all(x in h for x in ('"mediatek,mtk-xhci"', '"sys_ck"', '"mac"'))
        assert all(x not in h for x in ("vbus-supply","vusb33-supply","ippc"))
    xprobe=fn(xhci,"static int xhci_mtk_probe(")
    assert xprobe.index("bl8000_xhci_owned") < xprobe.index("devm_regulator_get")
    assert xprobe.count("usb_add_hcd(")==2
    before=xprobe.split("usb_add_hcd(",1)[0]
    assert 'if (mtk->parent_power)' in before and before.count("->power_budget = 500;")==2
    assert 'xhci->shared_hcd->power_budget = 500;' in before
    assert 'hdev->bus_mA = hcd->power_budget;' in (root/'drivers/usb/core/hub.c').read_text()
    assert 'usb_get_max_power(udev, c) > udev->bus_mA' in (root/'drivers/usb/core/generic.c').read_text()
    assert "if (!mtk->parent_power)" in xprobe
    assert "DMA_BIT_MASK(32)" in xprobe and "imod_interval = 5000" in xprobe
    assert "suppress_bind_attrs" in ext
    assert "if (ext->role == USB_ROLE_HOST" in fn(ext,"static void mtk_usb_extcon_detect_cable(")
    assert "WQ_FREEZABLE" in fn(ext, "static int mtk_usb_extcon_probe(")
    gate = fn(ext, "int bl8000_usb_suspend_ready(")
    for name in ("mt6877_tcpc_suspend_ready", "bl8000_route_quiet",
                 "mt6360_bc12_suspend_ready"):
        assert name + "(" in gate
    for side_effect in ("queue_work(", "flush_work(", "usb_role_switch_set_role("):
        assert side_effect not in gate
    hold = fn(plat, "static int bl8000_mtu3_sleep(")
    assert all(token in hold for token in ("USB_ROLE_NONE", "USB_STATE_NOTATTACHED",
                                          "mtu->softconnect", "s->sleep_held",
                                          "s->role_changing"))
    assert not any(op in hold for op in ("mtu3_readl(", "mtu3_writel(",
                                        "ssusb_smc_request(", "usb_del_gadget_udc("))
    for name in ("mtu3_suspend", "mtu3_resume"):
        suspend = fn(plat, "static int __maybe_unused " + name + "(")
        assert suspend.index("bl8000_mtu3_sleep(") < suspend.index("ssusb_smc_request(")
    setup=fn(mtk,"int ssusb_host_init(")
    assert setup.index("CONFIG_BL8000_PORT_LAB") < setup.index("of_platform_populate(")
    assert ".allow_userspace_control = false" in port
    # The final ID_GROUND cycles U2/U3 a second time *after* probe.
    # Run the clock checks and mailbox, not an always-successful stand-in.
    chunks=[fn(plat, "int ssusb_check_clocks("), fn(mtk, "int ssusb_host_enable(")]
    chunks+=[fn(dr,signature) for signature in (
        "static void toggle_opstate(", "static int ssusb_port0_switch(",
        "static int switch_port_to_host(", "static void switch_port_to_device(",
        "int ssusb_set_mailbox(")]
    chunks+=[fn(port,signature) for signature in (
        "static bool bl8000_host_layout(", "bool bl8000_xhci_owned(",
        "static int bl8000_host_bound(", "int bl8000_ssusb_state(", "int bl8000_ssusb_start(",
        "static void ssusb_role_leave(", "static int ssusb_role_enter(",
        "static void ssusb_publish_link(", "static int ssusb_role_sw_set(",
        "static ssize_t host_state_show(")]
    chunks+=[fn(ext,sig) for sig in (
        "static int bl8000_route_state(", "int bl8000_usb_idle(", "bool bl8000_usb_configured(",
        "static int bl8000_host_route(", "int bl8000_usb_host(")]
    chunks+=[fn(xhci,sig) for sig in ("static int xhci_mtk_ldos_enable(","static void xhci_mtk_ldos_disable(")]
    code=(here/'otg_io.c.in').read_text().replace("/* FUNCTIONS */","\n".join(chunks))
    with tempfile.TemporaryDirectory() as tmp:
        exe=Path(tmp)/"host"
        subprocess.run(shlex.split(os.environ.get("HOSTCC","cc")) +
                       ["-std=gnu11","-O2","-Wall","-Wextra","-Wformat=2","-Werror",
                        "-Wno-unused-parameter","-x","c","-","-o",str(exe)],
                       input=code,text=True,check=True)
        subprocess.run([exe],check=True)
