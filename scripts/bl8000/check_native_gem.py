#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check slot, pin and lifetime rules with the real DRM helpers and a fake allocator."""
from pathlib import Path
import sys
sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_native_layout import ROOT, run, part, types

DRM = ROOT / "drivers/gpu/drm"
gem = DRM / "bl8000-gem.c"
fixture = types + r"""
#define WARN_ON(x) (!!(x))
#define DRM_MODE_FB_MODIFIERS 2
#define GFP_KERNEL 1
#define SZ_4K 4096
#define __va(x) ((void *)(uintptr_t)(x))
#define container_of(x,t,m) ((t *)((char *)(x) - __builtin_offsetof(t,m)))
#define ARRAY_SIZE(a) (sizeof(a)/sizeof((a)[0]))
typedef int atomic_t;
static int atomic_read(atomic_t *x) { return *x; }
static void atomic_inc(atomic_t *x) { ++*x; }
static int atomic_xchg(atomic_t *x,int n) {int v=*x; *x=n;return v;}
static int atomic_cmpxchg(atomic_t *x,int old,int n) {int v=*x; if(v==old)*x=n;return v;}
struct mutex {bool held;};
static void mutex_lock(struct mutex *m){assert(!m->held);m->held=true;}
static void mutex_unlock(struct mutex *m){assert(m->held);m->held=false;}
struct drm_simple_display_pipe {int v;};
struct drm_gem_object;
struct drm_driver {void (*gem_free_object_unlocked)(struct drm_gem_object *);};
struct drm_device {struct drm_driver *driver;};
struct drm_gem_object {struct drm_device *dev; void *import_attach; size_t size;};
struct drm_framebuffer {struct drm_device *dev;unsigned pitches[4],offsets[4];struct drm_gem_object *obj;int refs;};
struct drm_plane_state {struct drm_framebuffer *fb; int *fence;};
static int dma_fence_get_status(int *f){return *f;}
static struct drm_gem_object *drm_gem_fb_get_obj(struct drm_framebuffer *fb,int i){assert(!i);return fb->obj;}
static void drm_framebuffer_get(struct drm_framebuffer *fb){fb->refs++;}
static void drm_framebuffer_put(struct drm_framebuffer *fb){assert(fb->refs>0);fb->refs--;}
static unsigned int publish,release,freed;
static void __clean_dcache_area_poc(void *a,size_t b){assert(a && b==BL_NATIVE_FRAME);publish++;}
static void wmb(void){}
static void drm_gem_object_release(struct drm_gem_object *obj){assert(obj);release++;}
static void kfree(void *p){assert(p);freed++;}
""" + part(DRM/"bl8000-direct.h","struct bl_direct_bo {","extern struct bl_direct_counts") + \
    part(gem,"static atomic_t slots", "int bl_direct_dumb_create(") + \
    gem.read_text()[gem.read_text().index("struct bl_direct_bo *bl_direct_buffer("):] + r"""
int main(void)
{
    struct bl8000_native_pool p={};
    struct drm_driver op={bl_direct_free};
    struct drm_device d={&op};
    struct bl_direct_bo bo={.gem={.dev=&d,.size=BL_NATIVE_FRAME}};
    struct drm_framebuffer f={.dev=&d,.pitches={4352},.obj=&bo.gem,.refs=1};
    struct drm_plane_state state={&f,NULL};
    int fence=0;
    assert(bl_native_rate(120));
    for(unsigned i=0;i<2;i++){
        unsigned home=i*2;
        assert(bl_native_layout(0x60000000,32178176,BIT(home),&p)==0);
        assert(bl_get_slot(&p)==(int)(2-home));
        assert(bl_get_slot(&p)==1);
        assert(bl_get_slot(&p)==-ENOSPC && bl_direct_allocated()==2 && !slots[home]);
        memset(slots,0,sizeof(slots));
    }
    p.home=1;assert(bl_get_slot(&p)==-EINVAL);
    p.home=0;bo.slot=bl_get_slot(&p);
    bo.phys=p.base+bo.slot*BL_NATIVE_FRAME;
    bo.pixels=__va(bo.phys);
    assert(bl_direct_buffer(&f)==&bo);
    f.offsets[0]=4;assert(!bl_direct_buffer(&f));f.offsets[0]=0;
    f.pitches[0]=4320;assert(!bl_direct_buffer(&f));f.pitches[0]=4352;
    bo.gem.import_attach=&d;assert(!bl_direct_buffer(&f));bo.gem.import_attach=NULL;
    assert(bl_direct_flush(&f,true)==-EPROTO);
    bo.gpu=(void*)1;
    assert(bl_direct_prepare_fb(NULL,&state)==-EBUSY && bl_direct_flush(&f,false)==-EBUSY);
    bo.gpu=NULL;bo.cpu_readers=1;
    assert(bl_direct_prepare_fb(NULL,&state)==-EBUSY);
    bo.cpu_readers=0;bo.needs_fence=true;
    assert(bl_direct_prepare_fb(NULL,&state)==-ENODATA && bl_direct_flush(&f,false)==-EAGAIN);
    state.fence=&fence;
    assert(bl_direct_prepare_fb(NULL,&state)==-EAGAIN);
    fence=-EIO;assert(bl_direct_prepare_fb(NULL,&state)<0);
    fence=1;assert(!bl_direct_prepare_fb(NULL,&state));
    assert(bo.prepared==1 && !bl_direct_flush(&f,true));
    assert(bo.visible==1 && f.refs==2 && publish==1 && !bo.needs_fence);
    bl_direct_free(&bo.gem);assert(!freed && slots[bo.slot]);
    assert(!bl_direct_prepare_fb(NULL,&state));
    assert(!bl_direct_flush(&f,true) && f.refs==3 && bo.visible==2);
    bl_direct_cleanup_fb(NULL,&state);bl_direct_drop(&f);
    assert(bo.visible==1 && bo.prepared==1);
    bl_direct_cleanup_fb(NULL,&state);bl_direct_drop(&f);
    assert(!bo.visible && !bo.prepared && f.refs==1 && !bo.access.held);
    bl_direct_free(&bo.gem);
    assert(release==1 && freed==1 && !bl_direct_allocated());
    bo.slot=bl_get_slot(&p);bo.phys=p.base+bo.slot*BL_NATIVE_FRAME;
    bo.pixels=__va(bo.phys);bo.stream=true;bo.gpu_only=true;bo.gpu=(void*)1;
    bo.needs_fence=true;state.fence=NULL;
    assert(bl_direct_prepare_fb(NULL,&state)==-ENODATA);
    bo.published=true;bo.pending_job=true;
    assert(bl_direct_prepare_fb(NULL,&state)==-EBUSY);
    bo.pending_job=false;bo.mapping=(void*)1;
    assert(bl_direct_prepare_fb(NULL,&state)==-EBUSY);
    bo.mapping=NULL;
    assert(!bl_direct_prepare_fb(NULL,&state));
    assert(!bl_direct_flush(&f,true) && bl_direct_counts.accepted==1);
    bl_direct_cleanup_fb(NULL,&state);bl_direct_drop(&f);
    bo.poisoned=true;
    assert(bl_direct_prepare_fb(NULL,&state)==-EIO);
    bo.gpu=NULL;bl_direct_free(&bo.gem);
    assert(bl_direct_allocated()==1 && freed==2);
    puts("DRM GEM: console slot excluded; GPU, reader, fence and scanout ownership passed");
    return 0;
}
"""
if __name__ == "__main__":
    run(fixture, "gem")
