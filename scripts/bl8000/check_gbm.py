#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host model of the real GBM exporter. No MMIO or physical display access."""
import sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_native_layout import ROOT, run, part
from check_native_prime import source, prime

model = source[:source.index("int main(void)")].replace(
    "struct dma_buf {void *priv; size_t size;};",
    "struct dma_buf {void *priv; size_t size; const void *ops;};")
model += """
#define READ_ONCE(x) (x)
static const int bl_direct_ops=1;
""" + part(ROOT/"include/uapi/drm/bl8000_drm.h", "#define BL8000_STREAM_ARM",
           "#define DRM_BL8000_STREAM") + part(
           prime,"bool bl8000_stream_buffer(","int bl_drm_stream(") + r"""
int main(void)
{
    struct bl_direct_bo b={.phys=0x60000000};
    struct dma_buf dma={&b.gem,BL_NATIVE_FRAME,&bl_direct_ops},wrong={0};
    struct dma_buf_attachment a={&gpu,&dma};
    struct sg_table *t;
    unsigned int clock=27;
    gpu.limit=65536;gpu.mask=~0UL;
    assert(!bl8000_stream_buffer(&wrong) && !bl8000_stream_buffer(NULL));
    assert(!bl8000_stream_job(&wrong, 0,0,false));
    bl8000_stream_done(&wrong,false);bl8000_stream_fault(&wrong);
    assert(!bl8000_stream_buffer(&dma));
    b.mapped_cpu=true;
    assert(bl_stream_transition(&b,1,0,0,0)==-EBUSY);b.mapped_cpu=false;
    assert(!bl_stream_transition(&b,1,0,0,0) && b.stream);
    assert(bl_stream_transition(&b,1,0,0,0)==-EBUSY);
    b.gpu_only=true;
    assert(bl_cpu_begin(&dma,DMA_FROM_DEVICE)==-EBUSY);
    assert(bl_cpu_end(&dma,DMA_FROM_DEVICE)==-EINVAL);
    assert(!bl_prime_attach(&dma,&a));
    assert(bl_stream_transition(&b,2,clock,1,1)==-EINVAL);
    for(unsigned i=1;i<=200;i++){
        t=bl_prime_map(&a,DMA_BIDIRECTIONAL);
        assert(t==b.mapping && !b.published && t->nents==164);
        assert(bl8000_stream_job(&dma,0,i,true)<0);
        if(i>1){
            assert(bl8000_stream_job(&dma,clock+1,i,true)<0);
            assert(bl8000_stream_job(&dma,clock,i-1,true)<0);
        }
        assert(!bl8000_stream_job(&dma,clock,i,(i%2)==0));
        assert(bl8000_stream_job(&dma,clock,i+1,true)<0);
        assert(bl_stream_transition(&b,2,clock,i,1)==-EAGAIN);
        bl8000_stream_done(&dma,true);
        assert(bl_stream_transition(&b,2,clock,i,1)==-EAGAIN);
        bl_prime_unmap(&a,t,DMA_BIDIRECTIONAL);
        assert(!b.mapping);
        assert(bl_stream_transition(&b,2,clock,i-1,1)==-ESTALE);
        assert(bl_stream_transition(&b,2,clock+1,i,1)==-ESTALE);
        assert(bl_stream_transition(&b,2,clock,i,0)==-EAGAIN);
        assert(bl_stream_transition(&b,2,clock,i,-EIO)==-EIO);
        if(i%2){
            assert(bl_stream_transition(&b,2,clock,i,1)==-EIO);
            continue;
        }
        assert(!bl_stream_transition(&b,2,clock,i,1));
        assert(bl_stream_transition(&b,2,clock,i,1)==-ESTALE);
        b.prepared=1;assert(bl_prime_map(&a,DMA_BIDIRECTIONAL)==ERR_PTR(-EBUSY));
        b.visible=1;b.prepared=0;b.needs_fence=false;
        assert(bl_prime_map(&a,DMA_BIDIRECTIONAL)==ERR_PTR(-EBUSY));
        b.visible=0;
    }
    t=bl_prime_map(&a,DMA_BIDIRECTIONAL);
    assert(!bl8000_stream_job(&dma,clock,201,true));
    bl8000_stream_done(&dma,false);
    bl_prime_unmap(&a,t,DMA_BIDIRECTIONAL);
    assert(bl_stream_transition(&b,2,clock,201,1)==-EIO);
    assert(bl_direct_counts.jobs==201 && bl_direct_counts.sealed==100);
    assert(bl_direct_counts.faults==1);
    bl8000_stream_fault(&dma);
    assert(b.poisoned && !b.published && bl_direct_counts.faults==2);
    assert(bl_prime_map(&a,DMA_BIDIRECTIONAL)==ERR_PTR(-EBUSY));
    assert(bl_stream_transition(&b,2,clock,201,1)==-EIO);
    bl_prime_detach(&dma,&a);
    assert(!b.gpu && maps==unmaps && !tables && !b.access.held);
    puts("BL8000 GBM: 100 frame cycles, 201 jobs, unmap, ownership, failed jobs, stale/other fences and quarantine checked");
    return 0;
}
"""
if __name__=="__main__":
    run(model,"gbm")
