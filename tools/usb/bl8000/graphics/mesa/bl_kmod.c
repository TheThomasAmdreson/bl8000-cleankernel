/* SPDX-License-Identifier: MIT */
/* BL8000 Linux 4.19, GPU JM 11.38. Only the Panfrost compiler and Gallium
 * resource tracking are used. There is no second owner of the Mali MMIO.
 * The display is still the real DRM master; user handles indexing the
 * Panfrost BO array are never passed to the kernel as GEM names. */
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include "pan_kmod_backend.h"
#include "drm-uapi/panfrost_drm.h"
#include "drm-uapi/bl8000_drm.h"
#include "bl_kmod.h"

struct bl_bo {
   struct pan_kmod_bo base;
   struct bl_memory mem;
   uint32_t gem;
   int prime;
   uint32_t used;
};

struct bl_dev {
   struct pan_kmod_dev base;
   struct bl_jm jm;
   pthread_mutex_t lock;
   struct pan_kmod_vm *vm;
   struct bl_bo *live[BL_MAX_BO];
   size_t bytes;
   unsigned submissions, raster, publishes;
};

static struct pan_kmod_dev *
bl_create(int fd, uint32_t flags, drmVersionPtr version,
          const struct pan_kmod_allocator *allocator)
{
   struct stat actual, node;
   uint64_t caps=0;
   if (!version || strcmp(version->name,BL_STREAM_DEVICE) ||
       version->version_major!=0 || version->version_minor!=16 ||
       fstat(fd,&actual) || lstat("/dev/dri/card0",&node) ||
       !S_ISCHR(node.st_mode) || node.st_ino!=actual.st_ino ||
       node.st_dev!=actual.st_dev || node.st_rdev!=actual.st_rdev ||
       major(actual.st_rdev)!=226 || minor(actual.st_rdev)!=0 ||
       drmGetCap(fd,DRM_CAP_SYNCOBJ,&caps) || caps!=1 ||
       drmGetCap(fd,DRM_CAP_PRIME,&caps) || !(caps & DRM_PRIME_CAP_EXPORT))
      return NULL;

   struct bl_dev *d=pan_kmod_alloc(allocator,sizeof(*d));
   if (!d) return NULL;
   int rc=bl_jm_open(&d->jm);
   if (rc || pthread_mutex_init(&d->lock,NULL)) {
      fprintf(stderr,"bl8000_gl=failed step=context rc=%d\n",rc ? rc : -EIO);
      if (!rc) bl_jm_close(&d->jm);
      pan_kmod_free(allocator,d);
      return NULL;
   }
   pan_kmod_dev_init(&d->base,fd,flags,version,&bl_kmod_ops,allocator);
   fprintf(stderr,"bl8000_gl=ready model=G68 abi=11.38 cores=4 backend=jm\n");
   return &d->base;
}

static void
bl_destroy(struct pan_kmod_dev *dev)
{
   struct bl_dev *d=(struct bl_dev*)dev;
   fprintf(stderr,"bl8000_gl=closed jobs=%u fragment=%u published=%u bytes=%zu failed=%u\n",
           d->submissions,d->raster,d->publishes,d->bytes,(unsigned)d->jm.failed);
   bl_jm_close(&d->jm);
   pthread_mutex_destroy(&d->lock);
   pan_kmod_dev_cleanup(dev);
   pan_kmod_free(dev->allocator,d);
}

static void
bl_props(const struct pan_kmod_dev *dev, struct pan_kmod_dev_props *props)
{
   const struct bl_chip *p=&((const struct bl_dev*)dev)->jm.chip;
   memset(props,0,sizeof(*props));
   props->gpu_prod_id=p->product;
   props->gpu_revision=p->revision;
   props->shader_present=p->shaders;
   props->tiler_features=p->tiler;
   props->mem_features=p->mem;
   props->mmu_features=p->mmu;
   memcpy(props->texture_features,p->texture,sizeof(p->texture));
   /* Follow Mesa's Valhall defaults only for unimplemented zero registers.
    * Do not advertise AFBC modifiers or uncalibrated GPU timestamps. */
   props->afbc_features=1; /* Mesa 24.3: zero would advertise AFBC. */
   props->max_threads_per_core=p->thread ? p->thread : 512;
   props->max_threads_per_wg=p->group ? p->group : props->max_threads_per_core;
   props->max_tasks_per_core=MAX2(p->features>>24,1);
   props->num_registers_per_core=p->features&0xffff;
   if (!props->num_registers_per_core)
      props->num_registers_per_core=props->max_threads_per_core*32;
   props->max_tls_instance_per_core=p->tls ? p->tls : props->max_threads_per_core;
}

static int
bl_scanout(struct bl_dev *d, struct bl_bo *b)
{
   struct drm_mode_create_dumb req={.width=1080,.height=2460,.bpp=32};
   if (drmIoctl(d->base.fd,DRM_IOCTL_MODE_CREATE_DUMB,&req)) return -errno;
   b->gem=req.handle;
   if (!b->gem || req.pitch!=BL_STRIDE || req.size!=BL_FRAME_BYTES) return -EPROTO;
   struct drm_bl8000_stream arm={
      .op=BL8000_STREAM_ARM,.handle=b->gem,.fence_fd=-1,
   };
   if (drmIoctl(d->base.fd,DRM_IOCTL_BL8000_STREAM,&arm)) return -errno;
   if (drmPrimeHandleToFD(d->base.fd,b->gem,DRM_CLOEXEC|DRM_RDWR,&b->prime))
      return -errno;
   return bl_jm_import(&d->jm,&b->mem,b->prime);
}

static void
bl_release_mem(struct bl_dev *d,struct bl_bo *b)
{
   int err=bl_jm_free(&b->mem);
   if (b->prime>=0 && close(b->prime)) err=-errno;
   if (b->gem) {
      struct drm_mode_destroy_dumb req={.handle=b->gem};
      if (drmIoctl(d->base.fd,DRM_IOCTL_MODE_DESTROY_DUMB,&req)) err=-errno;
   }
   if (err) {
      d->jm.failed=true;
      fprintf(stderr,"bl8000_gl=failed step=free rc=%d\n",err);
   }
}

static struct pan_kmod_bo *
bl_alloc(struct pan_kmod_dev *dev, struct pan_kmod_vm *vm,
         size_t size, uint32_t flags)
{
   struct bl_dev *d=(struct bl_dev*)dev;
   struct bl_bo *b;
   unsigned h;
   int rc=-ENOMEM;
   if (flags&~(PAN_KMOD_BO_FLAG_EXECUTABLE | PAN_KMOD_BO_FLAG_ALLOC_ON_FAULT |
               PAN_KMOD_BO_FLAG_NO_MMAP | BL_SCAN_FLAG)) return NULL;
   if (!size || size%4096 || size>128u*1024*1024) return NULL;
   if ((flags&BL_SCAN_FLAG) &&
       (size!=BL_FRAME_BYTES || flags!=(BL_SCAN_FLAG|PAN_KMOD_BO_FLAG_NO_MMAP))) return NULL;
   pthread_mutex_lock(&d->lock);
   if (d->jm.failed || d->bytes>512u*1024*1024-size) goto reject;
   for (h=1;h<BL_MAX_BO && d->live[h];h++) {}
   if (h>=BL_MAX_BO) goto reject;
   b=pan_kmod_dev_alloc(dev,sizeof(*b));
   if (!b) goto reject;
   b->prime=-1;
   if (flags&BL_SCAN_FLAG) rc=bl_scanout(d,b);
   else rc=bl_jm_alloc(&d->jm,&b->mem,size,flags&PAN_KMOD_BO_FLAG_EXECUTABLE,
                       !(flags&PAN_KMOD_BO_FLAG_NO_MMAP));
   if (rc) {
      bl_release_mem(d,b);
      pan_kmod_dev_free(dev,b);
      goto reject;
   }
   pan_kmod_bo_init(&b->base,dev,vm,size,flags,h);
   d->live[h]=b;
   d->bytes+=size;
   pthread_mutex_unlock(&d->lock);
   return &b->base;
reject:
   pthread_mutex_unlock(&d->lock);
   fprintf(stderr,"bl8000_gl=failed step=%s rc=%d\n",
           flags&BL_SCAN_FLAG ? "scanout" : "allocate",rc);
   return NULL;
}

static void
bl_free(struct pan_kmod_bo *bo)
{
   struct bl_dev *d=(struct bl_dev*)bo->dev;
   struct bl_bo *b=(struct bl_bo*)bo;
   pthread_mutex_lock(&d->lock);
   assert(d->live[bo->handle]==b && d->bytes>=bo->size);
   d->live[bo->handle]=NULL;
   d->bytes-=bo->size;
   bl_release_mem(d,b);
   pthread_mutex_unlock(&d->lock);
   pan_kmod_dev_free(bo->dev,bo);
}

void *
bl_kmod_cpu(struct pan_kmod_bo *bo)
{
   struct bl_bo *b=(struct bl_bo *)bo;
   if (!bl_is_jm(bo->dev) || !b->mem.cpu || b->gem) return MAP_FAILED;
   return b->mem.va;
}

uint32_t
bl_kmod_gem(const struct pan_kmod_bo *bo)
{
   return bl_is_jm(bo->dev) ? ((const struct bl_bo*)bo)->gem : 0;
}

int
bl_kmod_export(const struct pan_kmod_bo *bo)
{
   const struct bl_bo *b=(const struct bl_bo*)bo;
   if (!bl_kmod_gem(bo) || b->prime<0) return -1;
   return fcntl(b->prime,F_DUPFD_CLOEXEC,3);
}

static struct pan_kmod_bo *
bl_no_import(struct pan_kmod_dev *dev, uint32_t handle, size_t size, uint32_t flags)
{
   /* No arbitrary client or camera buffers. Wayland clients use wl_shm. */
   return NULL;
}

static off_t
bl_no_offset(struct pan_kmod_bo *bo)
{
   return -1;
}

static bool
bl_wait(struct pan_kmod_bo *bo, int64_t ns, bool read_only)
{
   struct bl_dev *d=(struct bl_dev*)bo->dev;
   if (ns==0) {
      if (pthread_mutex_trylock(&d->lock)) return false;
   } else pthread_mutex_lock(&d->lock);
   bool ok=!d->jm.failed;
   pthread_mutex_unlock(&d->lock);
   return ok;
}

static struct pan_kmod_vm *
bl_vm_create(struct pan_kmod_dev *dev, uint32_t flags, uint64_t start,
             uint64_t range)
{
   struct bl_dev *d=(struct bl_dev*)dev;
   if (d->vm || !(flags&PAN_KMOD_VM_FLAG_AUTO_VA)) return NULL;
   d->vm=pan_kmod_dev_alloc(dev,sizeof(*d->vm));
   if (d->vm) pan_kmod_vm_init(d->vm,dev,0,flags);
   return d->vm;
}

static void
bl_vm_destroy(struct pan_kmod_vm *vm)
{
   ((struct bl_dev*)vm->dev)->vm=NULL;
   pan_kmod_dev_free(vm->dev,vm);
}

static int
bl_bind(struct pan_kmod_vm *vm, enum pan_kmod_vm_op_mode mode,
        struct pan_kmod_vm_op *ops, uint32_t count)
{
   if (mode!=PAN_KMOD_VM_OP_MODE_IMMEDIATE && mode!=PAN_KMOD_VM_OP_MODE_DEFER_TO_NEXT_IDLE_POINT)
      return -1;
   for (uint32_t i=0;i<count;i++) {
      struct pan_kmod_vm_op *op=ops+i;
      if (pan_kmod_vm_op_check(vm,mode,op)) return -1;
      if (op->type==PAN_KMOD_VM_OP_TYPE_MAP) {
         struct bl_bo *b=(struct bl_bo *)op->map.bo;
         if (op->map.bo_offset || !b || b->base.dev!=vm->dev ||
             op->va.size!=b->base.size || !b->mem.va) return -1;
         op->va.start=(uintptr_t)b->mem.va;
      } else if (op->type!=PAN_KMOD_VM_OP_TYPE_UNMAP) return -1;
   }
   return 0;
}

static int
bl_acquire_sync(struct bl_dev *d,const struct drm_panfrost_submit *job)
{
   if (!job->in_sync_count) return 0;
   if (!job->in_syncs || job->in_sync_count!=1) return -EINVAL;
   uint32_t handle=*(uint32_t *)(uintptr_t)job->in_syncs;
   struct timespec t;
   if (clock_gettime(CLOCK_MONOTONIC,&t)) return -errno;
   int64_t until=(int64_t)t.tv_sec*1000000000+t.tv_nsec+1500000000;
   if (!handle || drmSyncobjWait(d->base.fd,&handle,1,until,0,NULL)) return -EIO;
   return 0;
}

int
bl_kmod_submit(struct pan_kmod_dev *dev,const struct drm_panfrost_submit *job,
               bool tiler)
{
   struct bl_dev *d=(struct bl_dev*)dev;
   struct bl_bo *display=NULL;
   bool fragment=job->requirements&PANFROST_JD_REQ_FS;
   bool found=false;
   uint64_t code_window=UINT64_MAX;
   uint32_t *ids=(uint32_t *)(uintptr_t)job->bo_handles;
   int rc=0,proof=-1;
   const char *step="resources";

   if (!ids || !job->bo_handle_count || job->bo_handle_count>BL_MAX_BO ||
       !job->jc || (job->requirements&~PANFROST_JD_REQ_FS)) {
      errno=EINVAL;
      return -1;
   }
   pthread_mutex_lock(&d->lock);
   if (d->jm.failed) { rc=-EIO; goto done; }
   rc=bl_acquire_sync(d,job);
   if (rc) goto done;
   uint32_t token=d->jm.serial+1;
   for (uint32_t i=0; i<job->bo_handle_count; i++) {
      struct bl_bo *b=ids[i]<BL_MAX_BO ? d->live[ids[i]] : NULL;
      if (!b || !b->mem.va) { rc=-ENOENT; goto done; }
      if (b->used==token) continue;
      b->used=token;
      /* The INTERNAL_BLEND instruction carries a low 32-bit PC.
       * Match the fragment shader's upper bits even in a release build.
       * BASE_MEM_GPU_VA_SAME_4GB_PAGE cannot be used on executable BOs. */
      if (fragment && b->mem.executable) {
         uint64_t addr=(uintptr_t)b->mem.va;
         if (code_window==UINT64_MAX) code_window=addr>>32;
         if ((addr>>32)!=code_window ||
             ((addr+b->mem.size-1)>>32)!=code_window) {
            rc=-ERANGE;
            goto done;
         }
      }
      if (b->gem) {
         if (display) { rc=-EXDEV; goto done; }
         display=b;
      }
      if (!b->gem && b->mem.cpu && !b->mem.executable &&
          job->jc>=(uintptr_t)b->mem.va &&
          job->jc-(uintptr_t)b->mem.va<=b->mem.size-32) found=true;
      rc=bl_jm_cache(&d->jm,&b->mem,true);
      if (rc) goto done;
   }
   if (!found) { rc=-ERANGE; goto done; }
   step=fragment ? "fragment" : tiler ? "tiler" : "compute";
   rc=bl_jm_run(&d->jm,job->jc,fragment,tiler,
                 display ? &display->mem : NULL,&proof);
   if (rc) goto done;
   d->submissions++;
   d->raster+=fragment;
   step="cache";
   for (uint32_t i=0;i<job->bo_handle_count;i++) {
      struct bl_bo *b=d->live[ids[i]];
      if (b->used!=token) continue;
      b->used=0;
      rc=bl_jm_cache(&d->jm,&b->mem,false);
      if (rc) goto done;
   }
   if (display && fragment) {
      struct drm_bl8000_stream publish={
         .handle=display->gem,.op=BL8000_STREAM_PUBLISH,.fence_fd=proof,
      };
      step="publish";
      if (drmIoctl(dev->fd,DRM_IOCTL_BL8000_STREAM,&publish)) {
         rc=-errno;
         goto done;
      }
      d->publishes++;
   }
   if (job->out_sync) {
      step="syncobj";
      if (drmSyncobjImportSyncFile(dev->fd,job->out_sync,proof)) rc=-EIO;
   }
done:
   if (proof>=0) close(proof);
   if (rc) {
      fprintf(stderr,"bl8000_gl=failed step=%s rc=%d submitted=%u\n",
                 step,rc,d->submissions);
      d->jm.failed=true;
   }
   pthread_mutex_unlock(&d->lock);
   if (rc) errno=-rc;
   return rc ? -1 : 0;
}

static uint64_t
bl_no_timestamp(const struct pan_kmod_dev *dev)
{
   /* No pipe capability advertises these counters. */
   return 0;
}

const struct pan_kmod_ops bl_kmod_ops={
   .dev_create=bl_create,
   .dev_destroy=bl_destroy,
   .dev_query_props=bl_props,
   .bo_alloc=bl_alloc,
   .bo_free=bl_free,
   .bo_import=bl_no_import,
   .bo_get_mmap_offset=bl_no_offset,
   .bo_wait=bl_wait,
   .vm_create=bl_vm_create,
   .vm_destroy=bl_vm_destroy,
   .vm_bind=bl_bind,
   .query_timestamp=bl_no_timestamp,
};
