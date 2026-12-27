#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise actual MT6360 protocol/queue code with no hardware or power I/O."""
from pathlib import Path
import argparse
import hashlib
import os
import re
import shlex
import struct
import subprocess
import tempfile

here = Path(__file__).resolve().parent
root = here.parents[4]
usb = root / 'drivers/usb/typec'

def check_stock(path):
    data = path.read_bytes()
    assert hashlib.sha256(data).hexdigest() == (
        'd3e99b245c0bf891e009d77b1ff56816b5f0f5f2abb33f5432ab4df801059c35')

    def word(offset):
        return struct.unpack_from('<I', data, offset)[0]

    def branch(pc):
        op = word(pc)
        assert op >> 26 == 0x25
        return pc + (((op & 0x3ffffff) ^ 0x2000000) - 0x2000000) * 4

    def mov(pc):
        w = word(pc)
        assert w & 0xffe00000 in (0x52800000, 0x12800000)
        n = (w >> 5) & 0xffff
        return n if w & 0x40000000 else (~n & 0xff)

    for pc, target in {
        0xb3633c: 0xb3dd04,   # tcpci_set_polarity
        0xb36350: 0xb3dbf4,   # tcpci_set_cc
        0xb36384: 0xb3e9f0,   # tcpci_source_vbus
        0xb31830: 0xb31ea4, 0xb318fc: 0xb31a94, 0xb31908: 0xb31ea4,
        0x0af74c: 0xb39a74, 0x0af784: 0xb3c73c, 0x0af7fc: 0xb3c73c,
        0x0afa38: 0xb3c5b4, 0x0af268: 0xb3b11c,
        0xb2ea40: 0x22e9ac, 0xb32f1c: 0x81dd08, 0xb32f28: 0x1d8874,
        0xb32f58: 0x21f1a0, 0xb32f84: 0x21f354,
    }.items():
        assert branch(pc) == target, hex(pc)

    for pc, value in {
        0xb2fcb8: 0x867f, 0xb30850: 0x1a, 0xb36378: 5000,
        0xb3178c: 0x2e, 0xb31858: 0x2f, 0xb31994: 0x30, 0xb31998: 4,
        0xb31a0c: 0x34, 0xb31a4c: 0x404, 0xb31cd4: 0x51, 0xb31d40: 0x50,
        0xb31ec8: 0xca, 0xb31ecc: 0x88, 0xb31ed0: 0x54, 0xb31ed4: 0x10,
        0xb31fd4: 0x87, 0xb32034: 0x88, 0xb3b214: 50, 0xb4a974: 1750,
        0x0afa2c: 5000, 0x0afa30: 3000, 0xb32f14: 500,
    }.items():
        assert mov(pc) == value, hex(pc)

    for pc, opcode in {
        0xb30768: 0x1a88050a, 0xb3076c: 0x1a881509,
        0xb30824: 0x2a151108, 0xb3082c: 0x2a090916,
        0xb36330: 0x7100091f, 0xb36334: 0x1a9f17e1,
        0xb31764: 0x321f0135, 0xb319e8: 0x51000d08,
        0xb31afc: 0x121e7908, 0xb31bc0: 0x321f0108,
        0xb3b1e8: 0x0b08090a, 0xb3b1ec: 0x531e754a,
        0xb3b224: 0x7103fd1f, 0xb3b234: 0x39402fe8,
        0xb47874: 0x53040d28, 0xb4788c: 0xd364a949, 0xb47890: 0x33172968,
    }.items():
        assert word(pc) == opcode, hex(pc)
    assert word(0x1a7cddc + 4 * 50) == 120000
    assert word(0x1a7cddc + 4 * 51) == 10000
    print('Factory Image: MT6360 polarity, source, PD clocks, SOP register layout, '
          'APDO, 5 V probe, PPS units and periodic requests verified.')


def block(s, first, until):
    start = s.index(first)
    return s[start:s.index(until, start)]


def fn(s, first):
    return block(s, first, '\n}') + '\n}\n'


def strip(s):
    return re.sub(r'^#include.*$', '', s, flags=re.M)


for name in ('Documentation/bl8000/factory.dts',
             'arch/arm64/boot/dts/mediatek/bl8000/mt6877-bl8000-lk.dts'):
    dt = (root / name).read_text()
    port = dt.split('type_c_port0 {', 1)[1].split('bat-info0 {', 1)[0]
    if name.endswith('-lk.dts'):
        assert 'mt6360pd,intr_gpio_num = <0x18>;' in port
        overlay = (root / name.replace('-lk.dts', '-board.dtso')).read_text()
        assert 'mt6360pd,intr_gpio_num = <0x5>;' in overlay
        assert 'mt6360pd,intr_gpio = <0xffffffff 0x5 0x0>;' in overlay
        port = overlay + port
        dt = overlay + '\n' + dt
    assert 'enable_pe_5;' in dt
    for key, val in [('vta_cap_min',6800), ('vta_cap_max',11000),
                     ('ita_cap_min',1000), ('vta_step',20), ('idvchg_step',50)]:
        hit = re.search(r'^\s*'+key+r' = <(0x[0-9a-f]+)>;',dt,re.M)
        assert hit and int(hit[1],0)==val,(key, name)
    for field, wanted in [('mt-tcpc,role_def',5), ('mt-tcpc,rp_level',1),
                          ('mt6360pd,intr_gpio_num',5), ('pd,vid',0x29cf),
                          ('pd,pid',0x6360), ('pd,sink-pdo-size',1),
                          ('pd,source-pdo-size',1), ('pd,source-pdo-data',0x19096),
                          ('pd,sink-pdo-data',0x190c8)]:
        value = re.search(re.escape(field) + r' = <(0x[0-9a-f]+)>;', port)
        assert value and int(value[1],0) == wanted, (field, name)

driver = (usb/'tcpc_mt6360.c').read_text()
nominal = (usb/'mt6877_typec.c').read_text()
hw = (usb/'mt6877_tcpc_internal.h').read_text()
pd = (usb/'mt6360-port-pd.h').read_text()
lab = (usb/'mt6360-port-lab.h').read_text()
tcpm = (root/'include/linux/usb/tcpm.h').read_text()
proto = (root/'include/linux/usb/pd.h').read_text()
assert 'mt6360_read_cc(' in nominal and 'mt6360_set_rd(' in nominal
assert '#ifdef CONFIG_BL8000_PORT_LAB\n#include "mt6360-port-lab.h"\n#endif' in driver
assert '#ifdef CONFIG_BL8000_PORT_LAB\n\t&dev_attr_port_command.attr,' in driver
assert 'default y' not in block((usb/'Kconfig').read_text(), 'config BL8000_PORT_LAB','config TYPEC_TCPM')
for start in ('static void mt6360_stop_alert(', 'static void mt6360_shutdown('):
    code = fn(driver,start)
    assert code.index('mt6360_remove_port_attrs') < code.index('bl_shutdown')
    assert code.index('cancel_delayed_work_sync') < code.index('bl_shutdown')
assert 't->mode) != BL_SINK' in fn(driver,'static int __maybe_unused mt6360_i2c_suspend(')
sleep = fn(driver, 'static int __maybe_unused mt6360_i2c_suspend(')
assert sleep.index('down_trylock(') < sleep.index('mt6360_sleep_levels(')
assert 'mt6360_sleep_release(chip)' in sleep
assert 'mt6360_sleep_release(chip)' in fn(driver, 'static int __maybe_unused mt6360_i2c_resume(')
release = fn(driver, 'static void mt6360_sleep_release(')
assert release.index('up(&chip->suspend_lock)') < release.index('mod_delayed_work(')
levels = fn(driver, 'static int mt6360_sleep_levels(')
assert all(name in levels for name in ('TCPC_ROLE_CTRL', 'MT6360_RD_BOTH',
                                       'TCPC_POWER_STATUS', 'TCPC_CC_STATUS',
                                       'TCPC_ALERT_MASK', 'MT6360_MODE_CTRL3'))
assert all(name not in levels for name in ('write', 'mt6360_read', 'mt6360_update',
                                           'bl8000_vbus_enable', '__pm_stay_awake'))
assert 'pm_wakeup_ws_event' in fn(driver, 'static irqreturn_t mt6360_intr_handler(')
assert 'bl8000_usb_host(false' in lab and 'bl8000_sink_stop(' in lab
assert 'bl8000_vbus_enable(' not in fn(lab,'static void bl_slow_work(')
assert 'mt6360_read' not in fn(driver,'static ssize_t port_state_show(')
assert 'bl8000_' not in fn(driver,'static ssize_t port_state_show(')
assert 'capable(CAP_SYS_ADMIN)' in fn(lab,'static ssize_t port_command_store(')
assert 'wakeup_source_register(' in lab
assert len(re.findall(r'\bbl8000_vbus_enable\(', lab)) == 1
assert 'TCPC_CMD_SRC_VBUS' not in lab + pd

headers = [
    '#include "pd.h"',
    block(tcpm, '#define PD_T_TCPC_TX_TIMEOUT', '/**\n * struct tcpc_config'),
    block((usb/'tcpci.h').read_text(), '#define TCPC_VENDOR_ID', 'struct tcpci;'),
    block(hw, 'struct mt6877_cc_sample {', 'struct mt6877_typec {'),
    block(driver, '#define MT6360_VENDOR_ID', 'static const u8 mt6360_vend_alert_maskall'),
]
parts = [
    block(driver, 'struct mt6360_port_view {', 'static struct device_attribute dev_attr_port_state'),
    fn(driver, 'static void mt6360_cache_cc('),
    block(driver, 'static int mt6360_read_device(', 'static int mt6360_check_revision('),
    block(driver, 'static int mt6360_clear_vconn_protection(', 'static int mt6360_handle_alert('),
]
fixture = (here/'tcpc_io.c.in').read_text()
fixture = fixture.replace('/* HEADERS */','\n'.join(headers))
fixture = fixture.replace('/* TCPC */','\n'.join(parts))
fixture = fixture.replace('/* PORT */',strip(pd)+'\n'+strip(lab))
if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', type=Path, help='Optional uncompressed stock Image')
    args = parser.parse_args()
    if args.image:
        check_stock(args.image)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'tcpc'
        (Path(tmp) / 'pd.h').write_text(strip(proto))
        subprocess.run(shlex.split(os.getenv('HOSTCC','cc')) + [
            '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Wformat=2', '-Werror',
            '-Wno-unused-parameter', '-I', tmp, '-x', 'c', '-', '-o', str(exe)],
            input=fixture, text=True, check=True)
        subprocess.run([exe],check=True)
