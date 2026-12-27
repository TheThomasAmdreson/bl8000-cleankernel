#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check BL8000 SC8541 field layout against the Image and run the actual status path."""
import argparse
import hashlib
import os
from pathlib import Path
import shlex
import struct
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]


def check_image(path):
    img = path.read_bytes()
    if hashlib.sha256(img).hexdigest() != 'd3e99b245c0bf891e009d77b1ff56816b5f0f5f2abb33f5432ab4df801059c35':
        raise ValueError("unexpected BL8000 kernel")
    def word(off):
        return struct.unpack_from('<I', img, off)[0]
    for pc, offset, reg, lo, hi in [(0xd7247c, 0x178, 0x22, 0, 7),
                                   (0xd736f4, 0x160, 0x17, 6, 6),
                                   (0xd73cd0, 0x170, 0x17, 3, 3)]:
        insn = word(pc)
        if insn & 0xffc0001f != 0xf9400000 or ((insn >> 10) & 4095) * 8 != offset:
            raise ValueError(f'wrong field load at {pc:x}')
        field = (offset - 0x18) // 8
        if struct.unpack_from('<5I', img, 0x1aa4990 + field * 20) != (reg, lo, hi, 0, 0):
            raise ValueError(f'wrong field {field}')
    if word(0xd72494) != 0x7101051f or [word(0x1aa50c0 + 0x88*i) for i in range(5)] != list(range(0x18, 0x1d)):
        raise ValueError("unexpected chip comparison or IRQ register bank")
    print("SC8541 Image field offsets, chip comparison and separate IRQ register bank passed.")


def test_driver():
    driver = (root / 'drivers/power/supply/bl8000-sc8541.c').read_text()
    if any(w in driver for w in ('i2c_smbus_write', 'i2c_transfer(', 'request_irq(', 'regmap_write(')):
        raise ValueError("unexpected I/O")
    code = driver[driver.index('#define SC8541_NODE'):driver.index('static struct kobj_attribute divider_attr')]
    preamble = r'''
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <errno.h>
#include <sys/types.h>
typedef uint32_t u32;
struct resource { int start; };
struct device_node { struct device_node *parent; };
struct kobject; struct kobj_attribute;
struct device { bool driver; struct device_node *of_node; };
struct i2c_adapter { struct device dev; int nr; };
struct i2c_client { struct device dev; struct i2c_adapter *adapter; int addr,flags; };
static struct device_node a, node = {&a};
static struct i2c_adapter adap = {{false,&a},6};
static struct i2c_client chip = {{false,&node},&adap,0x6a,0};
static int fault, reads, id, status, refs;
static bool locked;
#define BIT(n) (1U<<(n))
#define PAGE_SIZE 4096
#define scnprintf snprintf
#define capable(x) (fault!=1)
#define of_find_node_by_path(x) (fault==2?NULL:&node)
#define of_machine_is_compatible(x) (fault!=3)
#define of_device_is_compatible(n,c) (!strcmp((n)==&a?"mediatek,i2c":"sc,sc8541-standalone",(c)))
#define of_device_is_available(n) (fault!=4)
#define of_property_count_u32_elems(a,b) 1
#define of_property_read_u32(n,k,v) (*(v)=(n)==&a?6:0x6a,0)
#define of_property_read_string(n,k,v) (*(v)="primary_divider_chg",0)
#define of_address_to_resource(n,i,r) ((r)->start=fault==5?0:0x11f00000,0)
#define resource_size(r) 0x1000
#define of_find_i2c_device_by_node(n) (fault==6?NULL:(refs++,&chip))
#define device_is_registered(d) (fault!=8)
#define i2c_check_functionality(a,f) (fault!=9)
#define put_device(d) assert(refs--==1)
#define of_node_put(n) ((void)0)
static bool device_trylock(struct device *d) {
    assert(!locked && d==&chip.dev);
    locked=fault!=7; return locked;
}
static void device_unlock(struct device *d){ assert(locked&&d==&chip.dev); locked=false; }
static int i2c_smbus_read_byte_data(struct i2c_client *c, int reg) {
    assert(c==&chip&&locked&&refs==1);
    if(!reads++){ assert(reg==0x22);return id; }
    assert(reads==2 && reg==0x17 && id==0x41);
    return status;
}
'''
    tests = r'''
static char buf[4096];
static int read_one(void){
    int ret;
    reads=0;
    ret=divider_show(NULL,NULL,buf);
    assert(!locked&&!refs);
    return ret;
}
int main(void){
    int i,enabled,low;
    id=0x41;
    for(fault=1;fault<=9;fault++)assert(read_one()<0&&!reads);
    fault=0; chip.dev.driver=true;assert(read_one()<0&&!reads);
    chip.dev.driver=false;chip.addr++;assert(read_one()<0&&!reads);
    chip.addr--;chip.flags=1;assert(read_one()<0&&!reads);
    chip.flags=0;adap.nr=5;assert(read_one()<0&&!reads);adap.nr=6;
    for(id=0;id<256;id++)if(id!=0x41)assert(read_one()==-ENODEV&&reads==1);
    id=-ETIMEDOUT;assert(read_one()==-ETIMEDOUT&&reads==1);
    id=0x41;status=-EIO;assert(read_one()==-EIO&&reads==2);
    for(i=0;i<256;i++){
        status=i;
        if(i==255){ assert(read_one()==-EIO); continue; }
        assert(read_one()>0&&reads==2);
        assert(sscanf(buf,"device=sc8541 id=41 enabled=%d vbus_low=%d",&enabled,&low)==2);
        assert(enabled==((i>>6)&1)&&low==((i>>3)&1));
    }
    puts("SC8541: bus/client refusals, 256 identities, 256 statuses and I/O errors passed.");
    return 0;
}
'''
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp)/'divider'
        subprocess.run(shlex.split(os.environ.get("HOSTCC", "cc")) +
                       ["-std=gnu89", "-O2", "-Wall", "-Wextra", "-Werror",
                        "-Wno-unused-parameter", "-x", "c", "-", "-o", str(exe)],
                       input=preamble + code + tests, text=True, check=True)
        subprocess.run([exe], check=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", nargs="?", type=Path)
    args = parser.parse_args()
    if args.image:
        check_image(args.image)
    test_driver()
