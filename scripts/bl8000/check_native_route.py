#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check a synthetic reconstruction of the two live LK layer shapes."""
from pathlib import Path
import sys
sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_native_layout import FB, part, run, types

ovl = FB / "bl8000-ovl.c"
policy = FB / "bl8000-route.h"
source = types + r"""
#define U32_MAX UINT32_MAX
#define GENMASK(h,l) ((uint32_t)((~0U<<(l)) & (~0U>>(31-(h)))))
#define BL_PITCH BL_NATIVE_PITCH
#define BL_FRAME BL_NATIVE_FRAME
#define BL_WIDTH BL_NATIVE_WIDTH
#define BL_HEIGHT BL_NATIVE_HEIGHT
#define __iomem
""" + part(ovl, "#define MMSYS_BASE", "static DEFINE_MUTEX(plane_lock)") + \
    part(ovl, "static int slot_of(", "/* A known main") + \
    part(ovl, "static bool linear_plane(", "static bool can_retire(") + \
    part(policy, "static int bl_native_ports(", "#endif") + r"""
static struct bl8000_compositor start(unsigned home, bool overlay)
{
    struct bl8000_compositor c = {
        .moving = true, .sampled = true, .first_frame = true,
        .base = 0x60000000, .slots = BIT(home),
        .retired = overlay, .written = overlay, .layers = overlay ? 2U : 1U
    };
    c.boot = (struct bl8000_route){
        .route = 9, .rdma = 1, .ien = 0x1e, .width = 1080, .height = 2460,
        .main = {.en=1,.roi=0x99c0438,.src=1,.cfg=0x21ff,.size=0x99c0438,
                 .pitch_hi=0x100000,.pitch=4352,.dma=1,.addr=c.base+home*BL_FRAME,
                 .path=0x7000001},
        .aux = {.en=1,.roi=0x99c0438,.src=overlay?2U:0,.cfg=0x21ff,.size=0x99c0438,
                 .pitch_hi=0x100000,.pitch=4320,.dma=1,.addr=c.base+BL_FRAME,
                 .path=0x7000005}
    };
    return c;
}

static void route(unsigned home, unsigned target, bool overlay)
{
    struct bl8000_compositor c=start(home,overlay), save=c;
    struct bl8000_route cur=c.boot, v;
    const uint32_t irq=0x7fc003;
    unsigned changes=0;
    struct bl8000_native_pool pool = {0};
    assert(!bl_native_layout(c.base,32178176,c.slots,&pool));
    assert(home==pool.home && bl_native_rate(120));
    cur.aux.src=0;
    cur.main.addr=c.base+target*BL_FRAME;
    cur.main.cfg=home==target?0x21ff:0x20ff;
    v=cur; v.main.cfg^=0x100;
    assert(bl_native_planes(&c,&v,home,target,0,irq,irq)==-ESTALE);
    assert(!bl_native_planes(&c,&cur,home,target,0,irq,irq));
    assert(bl_native_planes(&c,&cur,home,(target+1)%3,0,irq,irq)==-ESTALE);
    assert(bl_native_planes(&c,&cur,home,target,1,irq,irq)==-EIO);
    assert(bl_native_planes(&c,&cur,home,target,0,irq|4,irq)==-EIO);
    assert(bl_native_planes(&c,&cur,home,target,0,irq,irq|0x40)==-EIO);
    assert(bl_native_planes(&c,&cur,home,target,0,U32_MAX,irq)==-EIO);
    assert(bl_native_planes(&c,&cur,1,target,0,irq,irq)<0);
    assert(bl_native_planes(&c,&cur,32,target,0,irq,irq)<0);
    assert(bl_native_planes(&c,&cur,home,3,0,irq,irq)<0);
    for (size_t i=0;i<sizeof(cur);i++) {
        v=cur; ((unsigned char*)&v)[i]^=1;
        assert(bl_native_planes(&c,&v,home,target,0,irq,irq)<0);
        changes++;
    }
    assert(changes>=32);
    for (unsigned i=0;i<8;++i) {
        c=save;
        switch (i) {
        case 0:c.error=-5;break;
        case 1:c.sampled=false;break;
        case 2:c.pending=true;break;
        case 3:c.moving=false;break;
        case 4:c.first_frame=false;break;
        case 5:c.retired=!c.retired;break;
        case 6:c.written=!c.written;break;
        case 7:c.slots=5;break;
        }
        assert(bl_native_planes(&c,&cur,home,target,0,irq,irq)<0);
    }
}
int main(void)
{
    assert(!bl_native_ports(0,0));
    for (unsigned i=0;i<65536;i++) {
        const int expected=(i&1)?-EOPNOTSUPP:(i&0xff00)?-ERANGE:0;
        assert(bl_native_ports(i,0)==expected && bl_native_ports(0,i)==expected);
    }
    assert(bl_native_ports(0,U32_MAX)==-EIO && bl_native_ports(U32_MAX,0)==-EIO);
    for (unsigned home=0;home<=2;home+=2)
        for(unsigned target=0;target<3;target++) {
            route(home,target,true);
            route(home,target,false);
        }
    puts("OVL: 12 routes, auxiliary ownership, faults, address and LARB port checks passed");
    return 0;
}
"""
if __name__ == "__main__":
    run(source, "route")
