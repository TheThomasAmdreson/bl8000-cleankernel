#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Offline ownership and DMA mapping tests for the exact primary exporter."""
from pathlib import Path
import sys
sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_native_layout import ROOT, part, run

HERE = ROOT / "drivers/gpu/drm"
prime = HERE / "bl8000-prime.c"
source = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <errno.h>
#include <stdlib.h>
#include <stddef.h>
#include <stdbool.h>
#define PAGE_SIZE 4096UL
#define WARN_ON(x) (!!(x))
#define BIT(i) (1U<<(i))
#define GFP_KERNEL 0
#define atomic_inc(p) (++*(p))
#define container_of(x,t,m) ((t *)((char *)(x) - offsetof(t,m)))
#define min_t(t,a,b) ((t)(a)<(t)(b)?(t)(a):(t)(b))
#define round_down(x,a) ((x)&~((a)-1))
#define ERR_PTR(n) ((void*)(intptr_t)(n))
#define IS_ALIGNED(x,n) ((x)%(n)==0)
#define dma_rmb() do {} while(0)
#define kzalloc(size,flags) calloc(1,size)
#define kfree free
#define PHYS_PFN(x) ((x)/PAGE_SIZE)
#define pfn_to_page(x) ((x)*PAGE_SIZE)
#define sg_phys(s) ((s)->address)
#define sg_dma_address(s) ((s)->dma)
#define sg_dma_len(s) ((s)->len)
#define for_each_sg(s,a,n,i) for(i=0,a=(s);i<(n);i++,a++)
typedef uint32_t u32;
typedef uint64_t u64;
typedef int atomic_t;
typedef uint64_t phys_addr_t;
struct device { unsigned int limit; unsigned long mask; };
enum dma_data_direction { DMA_BIDIRECTIONAL, DMA_TO_DEVICE, DMA_FROM_DEVICE };
struct dma_buf {void *priv; size_t size;};
struct dma_buf_attachment {struct device *dev;struct dma_buf *dmabuf;};
struct scatterlist {uint64_t address,dma;size_t length,len;};
struct sg_table {struct scatterlist *sgl;unsigned nents,orig_nents;};
struct drm_gem_object {unsigned id;};
struct mutex {int held;};
static void mutex_lock(struct mutex *l){assert(!l->held);l->held=1;}
static void mutex_unlock(struct mutex *l){assert(l->held);l->held=0;}
static struct device gpu;
static bool bl_mali_owner(struct device *d){return d==&gpu;}
static unsigned dma_get_max_seg_size(struct device *d){return d->limit;}
static unsigned long dma_get_seg_boundary(struct device *d){return d->mask;}
static unsigned maps,unmaps,tables,fault;
static int sg_alloc_table(struct sg_table *t,unsigned n,int flags){
    (void)flags;if(fault==1)return -ENOMEM;
    assert(n>=1 && n<=2618);
    t->sgl=calloc(n,sizeof(*t->sgl)); assert(t->sgl);
    t->nents=t->orig_nents=n;tables++;
    return 0;
}
static void sg_free_table(struct sg_table *t){assert(tables);free(t->sgl);tables--;}
static void sg_set_page(struct scatterlist *sg,uint64_t p,size_t bytes,int offset){
    assert(!offset && p%4096==0 && bytes && bytes%4096==0);
    sg->address=p;sg->length=bytes;
}
static int dma_map_sg(struct device *dev, struct scatterlist *s,unsigned n,int dir){
    assert(dev==&gpu && dir==DMA_BIDIRECTIONAL);
    if(fault==2)return 0;
    for(unsigned i=0;i<n;i++) {
        uint64_t pos=s[i].address, end=pos+s[i].length-1;
        assert(!(pos%4096) && !(s[i].length%4096) && s[i].length<=gpu.limit);
        assert((pos&~gpu.mask)==(end&~gpu.mask));
        s[i].dma=pos;
        s[i].len=s[i].length;
    }
    maps++;
    if(fault==3)return n+1;
    if(fault==4)s[n-1].dma++;
    if(fault==5)s[n/2].len++;
    if(fault==6)s[n/2].address+=4096;
    return n;
}
static void dma_unmap_sg(struct device *d, struct scatterlist *s,unsigned n,int dir){
    assert(d==&gpu && s && n && dir==DMA_BIDIRECTIONAL);unmaps++;assert(unmaps==maps);
}
""" + part(ROOT / "include/linux/soc/mediatek/bl8000-native.h",
           "#define BL_NATIVE_WIDTH", "struct bl8000_native_pool") + \
    part(HERE / "bl8000-direct.h", "struct bl_direct_bo {", "extern struct bl_direct_counts") + \
    "struct bl_direct_counts bl_direct_counts;\n" + \
    part(prime, "static struct bl_direct_bo *exported", "static bool bl_mali_owner") + \
    part(prime, "static int bl_prime_attach", "/* Mandatory callbacks") + r"""
int main(void){
    struct bl_direct_bo b={0};
    struct dma_buf dma={&b.gem,BL_NATIVE_FRAME};
    struct dma_buf_attachment a={&gpu,&dma},other={&gpu,&dma},wrong={0,&dma};
    assert(bl_prime_attach(&dma,&wrong)==-ENODEV);
    assert(bl_cpu_end(&dma,DMA_FROM_DEVICE)==-EINVAL);
    assert(bl_cpu_begin(&dma,DMA_TO_DEVICE)==-EOPNOTSUPP);
    assert(bl_prime_attach(&dma,&a)==-EBUSY);
    b.cpu_writable=true;b.gpu_only=true;
    assert(bl_prime_attach(&dma,&a)==-EBUSY);
    b.cpu_writable=false;
    assert(!bl_cpu_begin(&dma,DMA_FROM_DEVICE));
    assert(bl_prime_attach(&dma,&a)==-EBUSY);
    assert(!bl_cpu_end(&dma,DMA_FROM_DEVICE));
    b.prepared=1;assert(bl_prime_attach(&dma,&a)==-EBUSY);b.prepared=0;
    b.visible=1;assert(bl_prime_attach(&dma,&a)==-EBUSY);b.visible=0;
    for(unsigned slot=0;slot<3;slot++)
    for(unsigned size=0;size<4;size++)
    for(unsigned small=0;small<2;small++)
    for(fault=0;fault<7;fault++){
        b.phys=0x60000000ULL+slot*BL_NATIVE_FRAME;
        b.needs_fence=false;
        gpu.limit=(unsigned[]){4096,65536,65537,UINT32_MAX}[size];
        gpu.mask=small?65535UL:~0UL;
        assert(!bl_prime_attach(&dma,&a));
        assert(bl_prime_attach(&dma,&other)==-EBUSY);
        assert(bl_cpu_begin(&dma,DMA_FROM_DEVICE)==-EBUSY);
        assert(bl_prime_map(&a,DMA_TO_DEVICE)==ERR_PTR(-EINVAL));
        assert(bl_prime_map(&other,DMA_BIDIRECTIONAL)==ERR_PTR(-EBUSY));
        struct sg_table *table=bl_prime_map(&a,DMA_BIDIRECTIONAL);
        if(!fault){
            assert(table && b.mapping==table && b.needs_fence);
            assert(bl_prime_map(&a,DMA_BIDIRECTIONAL)==ERR_PTR(-EBUSY));
            bl_prime_unmap(&a,table,DMA_BIDIRECTIONAL);
        }else assert(table==ERR_PTR(fault==1?-ENOMEM:-EIO) && !b.mapping && !b.needs_fence);
        assert(!tables && maps==unmaps && !b.access.held);
        bl_prime_detach(&dma,&a);
        assert(!b.gpu && !bl_cpu_begin(&dma,DMA_FROM_DEVICE));
        assert(!bl_cpu_end(&dma,DMA_FROM_DEVICE));
        if(!fault) assert(bl_prime_attach(&dma,&a)==-EBUSY);
    }
    b.needs_fence=false;
    assert(!bl_prime_attach(&dma,&a));gpu.limit=100;
    assert(bl_prime_map(&a,DMA_BIDIRECTIONAL)==ERR_PTR(-ERANGE));
    bl_prime_detach(&dma,&a);
    assert(bl_direct_counts.gpu_maps==24 && bl_direct_counts.gpu_unmaps==24);
    assert(bl_direct_counts.attaches==bl_direct_counts.detaches);
    puts("PRIME: 168 map cases, slot exclusion, CPU handoff and balanced DMA teardown passed");
    return 0;
}
"""
if __name__ == "__main__":
    run(source, "prime")
