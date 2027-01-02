/* SPDX-License-Identifier: MIT */
/* Native JM backend for the BL8000 Alpine compositor. The userspace ABI
 * comes from this exact build of Kbase. No commands from a control socket.
 * Keep the property, epoch, event and sync_file checks of the 0.15 test. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <unistd.h>
#include <time.h>
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/ioctl.h>
#include <linux/sync_file.h>
#include "bl_jm.h"
#include "gpu-jm.h"
/* The MT6877 UAPI includes one compile-time TNAX selection. These
 * four mutually exclusive platforms are absent from the board config. */
#ifndef IS_ENABLED
#define BL_ABI_CONFIG_MACH_MT6873 0
#define BL_ABI_CONFIG_MACH_MT6853 0
#define BL_ABI_CONFIG_MACH_MT6833 0
#define BL_ABI_CONFIG_MACH_MT6781 0
#define IS_ENABLED(option) BL_ABI_##option
#define BL_LOCAL_CONFIG
#endif
#include "mali_base_kernel.h"
#ifdef BL_LOCAL_CONFIG
#undef IS_ENABLED
#endif

#define BL_PAGE 4096u
#define BL_DDK "K:r32p1-00bet5(GPL)"
#define BL_TICKET UINT64_C(0x424c3031364a4d00)
_Static_assert(BASE_UK_VERSION_MAJOR == 11 && BASE_UK_VERSION_MINOR == 38, "UK 11.38");
_Static_assert(sizeof(void *) == 8 && sizeof(struct base_jd_atom)==64, "JM LP64");
_Static_assert(sizeof(struct base_jd_event_v2)==24, "JM event ABI");

static int
same_node(const char *a, const char *b)
{
   struct stat x, y;
   return !stat(a,&x) && !stat(b,&y) && S_ISDIR(x.st_mode) &&
          x.st_ino == y.st_ino && x.st_dev == y.st_dev;
}

static int
bl_deadline_ms(int64_t *now)
{
   struct timespec t;
   if (clock_gettime(CLOCK_MONOTONIC,&t) || t.tv_sec<0)
      return -1;
   *now = (int64_t)t.tv_sec*1000 + t.tv_nsec/1000000;
   return 0;
}

/* The value widths are encoded by Kbase in the low two bits of the key.
 * Never log the raw list. Check the FDT identity and the live core mask. */
static int
bl_decode(const uint8_t *p, size_t len, struct bl_chip *chip)
{
   uint64_t v[96]={0};
   uint8_t seen[96]={0};
   const uint8_t wanted[] = {
      KBASE_GPUPROP_PRODUCT_ID, KBASE_GPUPROP_L2_NUM_L2_SLICES,
      KBASE_GPUPROP_RAW_GPU_ID, KBASE_GPUPROP_RAW_SHADER_PRESENT,
      KBASE_GPUPROP_RAW_JS_PRESENT, KBASE_GPUPROP_RAW_JS_FEATURES_0,
      KBASE_GPUPROP_RAW_JS_FEATURES_1, KBASE_GPUPROP_RAW_MEM_FEATURES,
      KBASE_GPUPROP_RAW_MMU_FEATURES, KBASE_GPUPROP_RAW_TILER_FEATURES,
      KBASE_GPUPROP_RAW_TEXTURE_FEATURES_0, KBASE_GPUPROP_RAW_TEXTURE_FEATURES_1,
      KBASE_GPUPROP_RAW_TEXTURE_FEATURES_2, KBASE_GPUPROP_RAW_TEXTURE_FEATURES_3,
      KBASE_GPUPROP_RAW_THREAD_MAX_THREADS,
      KBASE_GPUPROP_RAW_THREAD_MAX_WORKGROUP_SIZE, KBASE_GPUPROP_RAW_THREAD_FEATURES,
      KBASE_GPUPROP_RAW_THREAD_TLS_ALLOC,
   };
   while (len) {
      uint32_t key;
      if (len<4) return -EPROTO;
      memcpy(&key,p,4);
      const unsigned id=key>>2, bytes=1u<<(key&3);
      if (!id || len<4+bytes) return -EPROTO;
      if (id<96) {
         if (seen[id]) return -EPROTO;
         seen[id]=(uint8_t)bytes;
         memcpy(&v[id],p+4,bytes);
         if (id==KBASE_GPUPROP_RAW_SHADER_PRESENT && bytes!=8) return -EPROTO;
      }
      len-=bytes+4;
      p+=bytes+4;
   }
   for (size_t i=0;i<sizeof(wanted);i++)
      if (seen[wanted[i]] != (wanted[i]==KBASE_GPUPROP_RAW_SHADER_PRESENT ? 8 :
                              wanted[i]==KBASE_GPUPROP_L2_NUM_L2_SLICES ? 1 : 4))
         return -EPROTO;

   uint32_t id=v[KBASE_GPUPROP_RAW_GPU_ID];
   if (v[KBASE_GPUPROP_PRODUCT_ID] != id>>16 || ((id>>16)&0xff0f) != 0x9004 ||
       ((id & 0xfff0) != 0x1000 && (id & 0xfff0) != 0x1010) ||
       v[KBASE_GPUPROP_RAW_SHADER_PRESENT]!=UINT64_C(0x50005) ||
       v[KBASE_GPUPROP_L2_NUM_L2_SLICES]!=2 || v[KBASE_GPUPROP_RAW_JS_PRESENT]!=7 ||
       !(v[KBASE_GPUPROP_RAW_JS_FEATURES_0] & (1u<<9)) ||
       (v[KBASE_GPUPROP_RAW_JS_FEATURES_1] & 0x90u) != 0x90u)
      return -ENODEV;
   chip->shaders=v[KBASE_GPUPROP_RAW_SHADER_PRESENT];
   chip->product=id>>16;
   chip->revision=id&0xffff;
   chip->mem=v[KBASE_GPUPROP_RAW_MEM_FEATURES];
   chip->mmu=v[KBASE_GPUPROP_RAW_MMU_FEATURES];
   chip->tiler=v[KBASE_GPUPROP_RAW_TILER_FEATURES];
   chip->texture[0]=v[KBASE_GPUPROP_RAW_TEXTURE_FEATURES_0];
   chip->texture[1]=v[KBASE_GPUPROP_RAW_TEXTURE_FEATURES_1];
   chip->texture[2]=v[KBASE_GPUPROP_RAW_TEXTURE_FEATURES_2];
   chip->texture[3]=v[KBASE_GPUPROP_RAW_TEXTURE_FEATURES_3];
   chip->thread=v[KBASE_GPUPROP_RAW_THREAD_MAX_THREADS];
   chip->group=v[KBASE_GPUPROP_RAW_THREAD_MAX_WORKGROUP_SIZE];
   chip->features=v[KBASE_GPUPROP_RAW_THREAD_FEATURES];
   chip->tls=v[KBASE_GPUPROP_RAW_THREAD_TLS_ALLOC];
   if (((chip->mem>>8)&15)!=1 || (chip->mmu&0xff)<32 || (chip->mmu&0xff)>48 || (chip->tiler&63)>20 ||
       chip->thread>4096 || chip->group>4096 || chip->tls>65536)
      return -ERANGE;
   return 0;
}

static int
bl_identity(int fd, struct bl_chip *chip)
{
   struct kbase_ioctl_version_check ver={0};
   struct kbase_ioctl_set_flags flags={0};
   struct kbase_ioctl_get_ddk_version ddk={0};
   struct kbase_ioctl_get_gpuprops props={0};
   uint8_t raw[2048]={0};
   char version[sizeof(BL_DDK)]={0};

   if (ioctl(fd,JM_REQUEST(KBASE_IOCTL_VERSION_CHECK),&ver) ||
       ver.major!=11 || ver.minor!=38 ||
       ioctl(fd,JM_REQUEST(KBASE_IOCTL_SET_FLAGS),&flags))
      return -EPROTONOSUPPORT;
   ddk.version_buffer=(uintptr_t)version;
   ddk.size=sizeof(version);
   if (ioctl(fd,JM_REQUEST(KBASE_IOCTL_GET_DDK_VERSION),&ddk)!=(int)sizeof(version) ||
       memcmp(version,BL_DDK,sizeof(version))) return -EPROTONOSUPPORT;
   int n=ioctl(fd,JM_REQUEST(KBASE_IOCTL_GET_GPUPROPS),&props);
   if (n<=0 || n>(int)sizeof(raw)) return -EPROTO;
   props.buffer=(uintptr_t)raw;
   props.size=n;
   if (ioctl(fd,JM_REQUEST(KBASE_IOCTL_GET_GPUPROPS),&props)!=n) return -EPROTO;
   return bl_decode(raw,(size_t)n,chip);
}

static int
bl_epoch(int fd, uint32_t *out)
{
   struct kbase_ioctl_disjoint_query query={0};
   if (ioctl(fd,JM_REQUEST(KBASE_IOCTL_DISJOINT_QUERY),&query)) return -EIO;
   *out=query.counter;
   return 0;
}

void
bl_jm_close(struct bl_jm *jm)
{
   if (jm->stream>=0) close(jm->stream);
   if (jm->tracking && jm->tracking!=MAP_FAILED) munmap(jm->tracking,BL_PAGE);
   if (jm->fd>=0) close(jm->fd);
   jm->fd=jm->stream=-1;
   jm->tracking=NULL;
}

int
bl_jm_open(struct bl_jm *jm)
{
   struct stat before, after;
   struct kbase_ioctl_stream_create create={.name="bl8000-mesa"};
   const char *path="/dev/mali0";
   const char *scope=getenv("BL8000_KBASE");
   char device[64];
   int ret;
   *jm=(struct bl_jm){.fd=-1,.stream=-1};
   if (!scope || strcmp(scope,"0.16") || getuid() || geteuid() ||
       sysconf(_SC_PAGESIZE)!=BL_PAGE || lstat(path,&before) ||
       !S_ISCHR(before.st_mode) || major(before.st_rdev)!=10 ||
       before.st_uid || before.st_gid || (before.st_mode&07777)!=0600) return -ENODEV;
   snprintf(device,sizeof(device),"/sys/dev/char/10:%u",minor(before.st_rdev));
   if (!same_node(device,"/sys/class/misc/mali0") ||
       !same_node("/sys/class/misc/mali0/device/driver","/sys/bus/platform/drivers/mali") ||
       !same_node("/sys/class/misc/mali0/device/of_node","/sys/firmware/devicetree/base/mali@13000000"))
      return -ENODEV;
   jm->fd=open(path,O_RDWR|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
   if (jm->fd<0) return -errno;
   ret=-ENODEV;
   if (fstat(jm->fd,&after) || before.st_dev!=after.st_dev || before.st_ino!=after.st_ino ||
       before.st_rdev!=after.st_rdev || !S_ISCHR(after.st_mode) ||
       after.st_uid || after.st_gid || (after.st_mode&07777)!=0600)
      goto fail;
   ret=bl_identity(jm->fd,&jm->chip);
   if (ret) goto fail;
   jm->tracking=mmap(NULL,BL_PAGE,PROT_NONE,MAP_SHARED,jm->fd,BASE_MEM_MAP_TRACKING_HANDLE);
   if (jm->tracking==MAP_FAILED) { ret=-errno; goto fail; }
   jm->stream=ioctl(jm->fd,JM_REQUEST(KBASE_IOCTL_STREAM_CREATE),&create);
   if (jm->stream<0 || fcntl(jm->stream,F_SETFD,FD_CLOEXEC)) { ret=-errno; goto fail; }
   ret=bl_epoch(jm->fd,&jm->epoch);
   if (!ret) return 0;
fail:
   bl_jm_close(jm);
   return ret;
}

static int
bl_map(struct bl_jm *jm, struct bl_memory *bo, size_t size, uint64_t cookie,
       uint64_t flags, uint64_t required, bool cpu)
{
   const uint64_t allowed=required | BASE_MEM_KERNEL_SYNC | BASE_MEM_CACHED_CPU |
                          BASE_MEM_NEED_MMAP;
   if ((flags&required)!=required || (flags&~allowed) ||
       cookie%BL_PAGE || cookie<BASE_MEM_COOKIE_BASE ||
       cookie>=BASE_MEM_COOKIE_BASE+64ull*BL_PAGE) return -EPROTO;
   void *p=mmap(NULL,size,cpu ? PROT_READ|PROT_WRITE : PROT_NONE,
                MAP_SHARED,jm->fd,(off_t)cookie);
   if (p==MAP_FAILED) return -errno;
   uintptr_t addr=(uintptr_t)p;
   if (!p || addr%BL_PAGE || addr >= (UINT64_C(1)<<48) - size ||
       ((flags & BASE_MEM_GPU_VA_SAME_4GB_PAGE) &&
        ((addr ^ (addr + size - 1)) >> 32))) {
      munmap(p,size);
      return -ERANGE;
   }
   *bo=(struct bl_memory){.va=p,.size=size,.cpu=cpu,
      .cache=cpu && !!(flags&BASE_MEM_CACHED_CPU),
      .executable=!!(flags&BASE_MEM_PROT_GPU_EX)};
   return 0;
}

int
bl_jm_alloc(struct bl_jm *jm, struct bl_memory *bo, size_t size,
            bool executable, bool cpu)
{
   if (jm->failed || !size || size%BL_PAGE || size>128u*1024*1024 ||
       (executable && !cpu)) return -EINVAL;
   /* Kbase restricts executable allocations to non-GPU-writable pages.
    * No host mapping ever has PROT_EXEC. Fully back the tiler heap. */
   uint64_t flags=BASE_MEM_PROT_GPU_RD|BASE_MEM_SAME_VA|
      (executable ? BASE_MEM_PROT_GPU_EX : BASE_MEM_PROT_GPU_WR);
   if (cpu) flags|=BASE_MEM_PROT_CPU_RD|BASE_MEM_PROT_CPU_WR;
   /* Mesa can reuse any invisible native BO for TLS. Never let it
    * straddle two 4 GiB VA windows. Imported scanout has its own path. */
   else flags|=BASE_MEM_GPU_VA_SAME_4GB_PAGE;
   union kbase_ioctl_mem_alloc op={.in={
      .va_pages=size/BL_PAGE, .commit_pages=size/BL_PAGE,
      .flags=flags | (cpu ? BASE_MEM_CACHED_CPU : 0),
   }};
   int r=ioctl(jm->fd,JM_REQUEST(KBASE_IOCTL_MEM_ALLOC),&op);
   if (r) return r<0 ? -errno : -EPROTO;
   r=bl_map(jm,bo,size,op.out.gpu_va,op.out.flags,flags,cpu);
   if (r) jm->failed=true; /* an unconsumed cookie is owned by this context */
   return r;
}

int
bl_jm_import(struct bl_jm *jm, struct bl_memory *bo, int prime)
{
   struct stat st;
   uint64_t flags=BASE_MEM_PROT_GPU_RD|BASE_MEM_PROT_GPU_WR|BASE_MEM_IMPORT_SHARED;
   union kbase_ioctl_mem_import op={.in={.flags=flags,
      .type=BASE_MEM_IMPORT_TYPE_UMM, .phandle=(uintptr_t)&prime}};
   if (jm->failed || prime<3 || fstat(prime,&st) || st.st_size!=BL_FRAME_BYTES)
      return -EINVAL;
   int r=ioctl(jm->fd,JM_REQUEST(KBASE_IOCTL_MEM_IMPORT),&op);
   if (r) return r<0 ? -errno : -EPROTO;
   if (op.out.va_pages!=BL_FRAME_BYTES/BL_PAGE)
      r=-EPROTO;
   else
      r=bl_map(jm,bo,BL_FRAME_BYTES,op.out.gpu_va,op.out.flags,
               flags|BASE_MEM_NEED_MMAP|BASE_MEM_CACHED_CPU,false);
   if (r) jm->failed=true;
   return r;
}

int
bl_jm_free(struct bl_memory *bo)
{
   if (bo->va && munmap(bo->va,bo->size)) return -errno;
   *bo=(struct bl_memory){0};
   return 0;
}

int
bl_jm_cache(struct bl_jm *jm, const struct bl_memory *bo, bool upload)
{
   if (!bo->va || !bo->size || jm->failed) return -EINVAL;
   if (!bo->cpu || !bo->cache || (!upload && bo->executable)) return 0;
   struct kbase_ioctl_mem_sync sync={
      .handle=(uintptr_t)bo->va,.user_addr=(uintptr_t)bo->va,
      .size=bo->size,.type=upload ? BASE_SYNCSET_OP_MSYNC : BASE_SYNCSET_OP_CSYNC,
   };
   int r=ioctl(jm->fd,JM_REQUEST(KBASE_IOCTL_MEM_SYNC),&sync);
   return !r ? 0 : r<0 ? -errno : -EPROTO;
}

static int
bl_poll(int fd,int64_t deadline)
{
   struct pollfd p={.fd=fd,.events=POLLIN};
   for (;;) {
      int64_t now;
      if (bl_deadline_ms(&now)) return -EIO;
      if (now>=deadline) return -ETIMEDOUT;
      int rc=poll(&p,1,(int)(deadline-now));
      if (rc<0 && errno==EINTR) continue;
      if (!rc) return -ETIMEDOUT;
      return rc==1 && (p.revents&POLLIN) &&
             !(p.revents&(POLLHUP|POLLNVAL|POLLERR)) ? 0 : -EIO;
   }
}

static int
bl_fence(int fd, int proof, int64_t end)
{
   struct kbase_ioctl_fence_validate validate={.fd=proof};
   struct sync_fence_info point={0};
   struct sync_file_info file={.num_fences=1,.sync_fence_info=(uintptr_t)&point};
   if (ioctl(fd,JM_REQUEST(KBASE_IOCTL_FENCE_VALIDATE),&validate)) return -EIO;
   int rc=bl_poll(proof,end);
   if (rc) return rc;
   if (ioctl(proof,JM_REQUEST(SYNC_IOC_FILE_INFO),&file) ||
       file.num_fences!=1 || file.status!=1 || point.status!=1 ||
       file.flags || point.flags || !point.timestamp_ns ||
       memcmp(point.driver_name,"mali",sizeof("mali")) ||
       memcmp(point.obj_name,"mali.timeline",sizeof("mali.timeline"))) return -EIO;
   return 0;
}

/* The JM ABI in the board driver creates the soft fence fd while
 * consuming the second atom, even when an earlier job fails. Consume
 * both tagged events, inspect the actual fence point and recheck the
 * disjoint counter before returning that fd. Never resubmit on EINTR. */
int
bl_jm_run(struct bl_jm *jm, uint64_t chain, bool fragment, bool tiler,
          const struct bl_memory *surface, int *out)
{
   struct base_external_resource ext={0};
   struct base_fence sync={.basep={.fd=-1,.stream_fd=jm->stream}};
   struct base_jd_atom atoms[2]={{0}};
   struct kbase_ioctl_job_submit submit={.addr=(uintptr_t)atoms,
      .nr_atoms=2,.stride=sizeof(atoms[0])};
   int64_t start;
   uint32_t epoch;
   if (!out) return -EINVAL;
   *out=-1;
   if (!chain || chain%8 || jm->failed || jm->serial>=UINT32_MAX-2 ||
       (fragment && tiler) || (surface && (!surface->va || surface->cpu ||
       surface->size!=BL_FRAME_BYTES))) return -EINVAL;
   if (bl_deadline_ms(&start) || bl_epoch(jm->fd,&epoch) || epoch!=jm->epoch)
      return -EIO;
   const int64_t end=start+1500;
   for (int i=0;i<2;i++) {
      atoms[i].atom_number=(base_atom_id)(i+1);
      atoms[i].prio=BASE_JD_PRIO_LOW;
      atoms[i].udata.blob[0]=BL_TICKET+(uint64_t)i;
      atoms[i].udata.blob[1]=++jm->serial;
      atoms[i].seq_nr=jm->serial;
   }
   atoms[0].jc=chain;
   atoms[0].core_req=fragment ? BASE_JD_REQ_FS :
                     BASE_JD_REQ_CS | (tiler ? BASE_JD_REQ_T : 0);
   if (surface) {
      ext.ext_resource=(uintptr_t)surface->va|BASE_EXT_RES_ACCESS_EXCLUSIVE;
      atoms[0].core_req|=BASE_JD_REQ_EXTERNAL_RESOURCES;
      atoms[0].nr_extres=1;
      atoms[0].extres_list=(uintptr_t)&ext;
   }
   atoms[1].jc=(uintptr_t)&sync;
   atoms[1].core_req=BASE_JD_REQ_SOFT_FENCE_TRIGGER;
   atoms[1].pre_dep[0].atom_id=1;
   atoms[1].pre_dep[0].dependency_type=BASE_JD_DEP_TYPE_DATA;
   int rc=ioctl(jm->fd,JM_REQUEST(KBASE_IOCTL_JOB_SUBMIT),&submit);
   int proof=sync.basep.fd;
   if (rc) rc=rc<0?-errno:-EPROTO;
   if (proof<3 || proof==jm->fd || proof==jm->stream) {
      proof=-1;
      if (!rc) rc=-EPROTO;
   }
   if (!rc && (sync.basep.stream_fd!=jm->stream || fcntl(proof,F_SETFD,FD_CLOEXEC)))
      rc=-EIO;
   unsigned pending=3;
   while (!rc && pending) {
      struct base_jd_event_v2 ev={0};
      rc=bl_poll(jm->fd,end);
      if (rc) break;
      ssize_t got=read(jm->fd,&ev,sizeof(ev));
      if (got<0 && (errno==EAGAIN || errno==EINTR)) continue;
      unsigned j=(unsigned)ev.atom_number-1;
      if (got!=(ssize_t)sizeof(ev) || j>=2 || !(pending&(1u<<j)) ||
          ev.udata.blob[0]!=atoms[j].udata.blob[0] ||
          ev.udata.blob[1]!=atoms[j].udata.blob[1]) { rc=-EPROTO;break; }
      if (ev.event_code!=BASE_JD_EVENT_DONE) { rc=-EIO;break; }
      pending&=~(1u<<j);
   }
   if (!rc) rc=bl_fence(jm->fd,proof,end);
   if (!rc && (bl_epoch(jm->fd,&epoch) || epoch!=jm->epoch)) rc=-EIO;
   if (rc) {
      if (proof>=0) close(proof);
      jm->failed=true;
      return rc;
   }
   *out=proof;
   return 0;
}
