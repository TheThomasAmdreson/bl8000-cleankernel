#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Apply the BL8000 GBM and JM backend to one verified Mesa source release."""
import argparse
import hashlib
import os
from pathlib import Path
import tarfile

HERE = Path(__file__).resolve().parent
TREE = HERE.parents[3]
DIGEST = "e641ae27191d387599219694560d221b7feaa91c900bcec46bf444218ed66025"
P = Path("src/gallium/drivers/panfrost")
K = Path("src/panfrost/lib/kmod")


def require(ok, text):
    if not ok:
        raise ValueError(text)


def extract(tar, dst):
    require(tar.is_file() and not tar.is_symlink() and tar.stat().st_size < 64*1024*1024,
            "expected unmodified mesa-24.3.4.tar.xz")
    with tar.open("rb") as stream:
        digest = hashlib.sha256()
        for block in iter(lambda: stream.read(65536), b""):
            digest.update(block)
        require(digest.hexdigest() == DIGEST, "wrong Mesa source SHA-256")
        stream.seek(0)
        dst.mkdir()
        with tarfile.open(fileobj=stream, mode="r|xz") as archive:
            for member in archive:
                if not member.isfile():
                    continue
                name = Path(member.name)
                require(not name.is_absolute() and name.parts[0] == "mesa-24.3.4" and
                        ".." not in name.parts, "unsafe archive entry")
                if name.parts[1] in (".ci-farms", ".gitlab-ci", "docs"):
                    continue
                target = dst.joinpath(*name.parts[1:])
                target.parent.mkdir(parents=True, exist_ok=True)
                with target.open("xb") as f:
                    f.write(archive.extractfile(member).read())
                target.chmod(0o755 if member.mode & 0o111 else 0o644)


def overlay(dst):
    require((dst/"VERSION").read_text().strip()=="24.3.4", "Mesa version")
    def replace(fn, before, after):
        f = dst / fn
        s = f.read_text()
        require(s.count(before)==1, f"unexpected context in {fn}: {before[:55]}")
        f.write_text(s.replace(before, after))

    # Use unmodified UAPI structures from this exact tree.
    base = TREE / "drivers/gpu/mediatek/bl8000/jm/include/uapi/gpu/arm/midgard"
    for n in ("mali_base_kernel.h", "mali_base_mem_priv.h", "mali_kbase_ioctl.h",
              "jm/mali_base_jm_kernel.h", "jm/mali_kbase_jm_ioctl.h",
              "gpu/mali_kbase_gpu_id.h", "gpu/mali_kbase_gpu_coherency.h"):
        f = dst/K/n
        f.parent.mkdir(exist_ok=True)
        f.write_bytes((base/n).read_bytes())
    jm = (HERE.parent/"alpine/gpu-jm.h").read_text()
    path = "../../../../drivers/gpu/mediatek/bl8000/jm/include/uapi/gpu/arm/midgard/"
    require(jm.count(path)==1, "unexpected JM include")
    (dst/K/"gpu-jm.h").write_text(jm.replace(path,""))
    (dst/"include/drm-uapi/bl8000_drm.h").write_bytes((TREE/"include/uapi/drm/bl8000_drm.h").read_bytes())
    for name in ("bl_jm.c", "bl_jm.h", "bl_kmod.c", "bl_kmod.h"):
        (dst/K/name).write_bytes((HERE/"mesa"/name).read_bytes())
    # Zig's driver needs the single-argument form for this GNU ld option.
    replace("src/gallium/targets/dri/meson.build",
            "['-Wl,--version-script', join_paths(meson.current_build_dir(), 'dri.sym')]",
            "['-Wl,--version-script=' + join_paths(meson.current_build_dir(), 'dri.sym')]")
    replace(K/"meson.build", "  'pan_kmod.c',",
            "  'pan_kmod.c',\n  'bl_jm.c',\n  'bl_kmod.c',")
    replace(K/"pan_kmod.c", '#include "pan_kmod.h"',
            '#include "pan_kmod.h"\n#include "bl_kmod.h"')
    replace(K/"pan_kmod.c", '} drivers[] = {',
            '} drivers[] = {\n   { BL_STREAM_DEVICE, &bl_kmod_ops },')

    # Mesa 93d2c51f2277c0a34ecb49ee6cf4d4c9278ad418 introduces the
    # Valhall v9 G68 model. 24.3 uses a flat product including arch_rev.
    # Retain the real ID in the device properties. Ignore only that revision
    # nibble in model selection, and only for LBEx on arch 9.0.
    props = Path('src/panfrost/lib/pan_props.c')
    replace(props, '        MODEL(0xa867,',
            '        MODEL(0x9094, 0, "G68",    "LBEx", HAS_ANISO,         16384, {}),\n'
            '        MODEL(0xa867,')
    replace(props, 'if (panfrost_model_list[i].gpu_id == gpu_id &&',
            'if ((panfrost_model_list[i].gpu_id == gpu_id ||\n'
            '           (panfrost_model_list[i].gpu_id == 0x9094 && (gpu_id & 0xff0f) == 0x9004)) &&')
    for name, header in (("pan_bo.c","pan_bo.h"),("pan_resource.c","pan_resource.h"),
                         ("pan_jm.c","pan_jm.h")):
        line = '#include "'+header+'"'
        replace(P/name, line, line+'\n#include "kmod/bl_kmod.h"')
    # No second userspace mapping of GPU virtual allocations. The backend
    # keeps the original SAME_VA map until the last BO reference disappears.
    replace(P/"pan_bo.c","   return kmod_bo_flags;",
            "   return kmod_bo_flags | (flags & BL_SCAN_FLAG);")
    replace(P/"pan_bo.c","   bo->ptr.cpu = pan_kmod_bo_mmap(",
            "   bo->ptr.cpu = bl_is_jm(bo->kmod_bo->dev) ? bl_kmod_cpu(bo->kmod_bo) :\n"
            "      pan_kmod_bo_mmap(")
    replace(P/"pan_bo.c","   if (os_munmap((void *)(uintptr_t)bo->ptr.cpu,",
            "   if (!bl_is_jm(bo->kmod_bo->dev) && os_munmap((void *)(uintptr_t)bo->ptr.cpu,")
    replace(P/"pan_bo.c","   int ret = pan_kmod_bo_export(bo->kmod_bo);",
            "   int ret = bl_is_jm(bo->kmod_bo->dev) ? bl_kmod_export(bo->kmod_bo) :\n"
            "      pan_kmod_bo_export(bo->kmod_bo);")
    replace(P/"pan_bo.c","   if (bo->flags & PAN_BO_SHARED || dev->debug & PAN_DBG_NO_CACHE)",
            "   if (bo->flags & (PAN_BO_SHARED | BL_SCAN_FLAG) || dev->debug & PAN_DBG_NO_CACHE)")
    replace(P/"pan_resource.c","      handle->handle = panfrost_bo_handle(rsrc->bo);",
            """      if (bl_is_jm(dev->kmod.dev)) {
         handle->handle = bl_kmod_gem(rsrc->bo->kmod_bo);
         if (!handle->handle) return false;
      } else {
         handle->handle = panfrost_bo_handle(rsrc->bo);
      }""")
    replace(P/"pan_resource.c","   panfrost_resource_setup(screen, so, modifier, template->format);",
            """   const bool primary = bl_is_jm(dev->kmod.dev) && (template->bind & PIPE_BIND_SCANOUT);
   if (primary) {
      if (template->width0 != 1080 || template->height0 != 2460 ||
          template->last_level || template->depth0 != 1 || template->array_size != 1 ||
          template->nr_samples > 1 || template->format != PIPE_FORMAT_B8G8R8X8_UNORM ||
          (modifier != DRM_FORMAT_MOD_INVALID && modifier != DRM_FORMAT_MOD_LINEAR)) {
         FREE(so);
         return NULL;
      }
      modifier = DRM_FORMAT_MOD_LINEAR;
   }
   panfrost_resource_setup(screen, so, modifier, template->format);
   if (primary) {
      if (so->image.layout.slices[0].row_stride != BL_STRIDE ||
          so->image.layout.slices[0].offset ||
          so->image.layout.data_size > BL_FRAME_BYTES ||
          so->image.layout.data_size < BL_STRIDE * 2460u || dev->ro) {
         FREE(so);
         return NULL;
      }
      so->modifier_constant = true;
   }""")
    replace(P/"pan_resource.c",".crc = panfrost_should_checksum(dev, pres),",
            ".crc = !(bl_is_jm(dev->kmod.dev) && (pres->base.bind & PIPE_BIND_SCANOUT)) &&\n"
            "             panfrost_should_checksum(dev, pres),")
    replace(P/"pan_resource.c",
            "      so->bo =\n         panfrost_bo_create(dev, so->image.layout.data_size, flags, label);",
            """      if (primary)
         flags |= BL_SCAN_FLAG | PAN_BO_SHARED | PAN_BO_SHAREABLE | PAN_BO_INVISIBLE;
      so->bo = panfrost_bo_create(dev, primary ? BL_FRAME_BYTES : so->image.layout.data_size,
                                    flags, label);""")
    replace(P/"pan_jm.c","   if (ctx->is_noop)\n      ret = 0;",
            """   if (bl_is_jm(dev->kmod.dev)) {
      bool tiler = !(reqs & PANFROST_JD_REQ_FS) && batch->jm.jobs.vtc_jc.first_tiler;
      ret = bl_kmod_submit(dev->kmod.dev, &submit, tiler);
   } else if (ctx->is_noop)
      ret = 0;""")


    # The preloaded blend shaders and descriptors live in screen pools,
    # not the two transient pools on a batch. Include those buffers in the
    # JM cache maintenance list when preserving a partially redrawn frame.
    replace(P/"pan_jm.c", "   assert(PAN_ARCH < 6 || !preload_job_count);",
            """   assert(PAN_ARCH < 6 || !preload_job_count);

   if (bl_is_jm(dev->kmod.dev)) {
      bool preload = fb->zs.preload.z || fb->zs.preload.s;
      for (unsigned i = 0; i < fb->rt_count; i++)
         preload |= fb->rts[i].preload;
      if (preload) {
         struct pan_fb_preload_cache *cache = &dev->fb_preload_cache;
         pthread_mutex_lock(&cache->shaders.lock);
         util_dynarray_foreach(&to_panfrost_pool(cache->shaders.pool)->bos,
                               struct panfrost_bo *, bo)
            panfrost_batch_add_bo(batch, *bo, PIPE_SHADER_FRAGMENT);
         pthread_mutex_unlock(&cache->shaders.lock);
         pthread_mutex_lock(&cache->rsds.lock);
         util_dynarray_foreach(&to_panfrost_pool(cache->rsds.pool)->bos,
                               struct panfrost_bo *, bo)
            panfrost_batch_add_bo(batch, *bo, PIPE_SHADER_FRAGMENT);
         pthread_mutex_unlock(&cache->rsds.lock);
      }
   }""")

    # The render endpoint is /dev/mali0. The associated primary DRM FD
    # provides sync objects and scanout. No renderD node or fictitious
    # device name is exposed to EGL extensions.
    replace('src/loader/loader.h','loader_is_device_render_capable(int fd);',
            'loader_is_device_render_capable(int fd);\nbool loader_is_bl8000(int fd);')
    replace('src/loader/loader.c','bool\nloader_is_device_render_capable(int fd)\n{',
            """bool
loader_is_bl8000(int fd)
{
   const char *mode = getenv("BL8000_KBASE");
   if (fd < 0 || !mode || strcmp(mode, "0.16"))
      return false;
   drmVersionPtr v = drmGetVersion(fd);
   bool board = v && v->name && !strcmp(v->name, "bl8000-mt6877") &&
                v->version_major == 0 && v->version_minor == 16;
   if (v)
      drmFreeVersion(v);
   return board;
}

bool
loader_is_device_render_capable(int fd)
{
   if (loader_is_bl8000(fd))
      return true;""")
    replace('src/loader/loader.c','loader_get_pci_id_for_fd(int fd, int *vendor_id, int *chip_id)\n{',
            'loader_get_pci_id_for_fd(int fd, int *vendor_id, int *chip_id)\n{\n'
            '   /* The display platform and Mali JM are not PCI devices. */\n'
            '   if (loader_is_bl8000(fd)) return false;')
    replace('src/loader/loader.c','loader_get_driver_for_fd(int fd)\n{\n   char *driver;',
            'loader_get_driver_for_fd(int fd)\n{\n   char *driver;\n'
            '   if (loader_is_bl8000(fd)) return strdup("panfrost");')
    replace('src/egl/main/egldevice.c','#include "egltypedefs.h"',
            '#include "egltypedefs.h"\n#include "loader.h"')
    replace('src/egl/main/egldevice.c','EGLBoolean\n_eglCheckDeviceHandle(EGLDeviceEXT device)\n{',
            """static _EGLDevice bl_device = { .extensions = "" };

EGLBoolean
_eglCheckDeviceHandle(EGLDeviceEXT device)
{
   if ((_EGLDevice *)device == &bl_device) return EGL_TRUE;""")
    replace('src/egl/main/egldevice.c','_eglFindDevice(int fd, bool software)\n{',
            '_eglFindDevice(int fd, bool software)\n{\n'
            '   if (!software && loader_is_bl8000(fd)) return &bl_device;')
    replace('src/gbm/backends/dri/gbm_dri.c',
            '   if (!force_sw) {\n      ret = dri_screen_create(dri, false);',
            """   if (loader_is_bl8000(dri->base.v0.fd)) {
      ret = force_sw ? -1 : dri_screen_create(dri, false);
   } else if (!force_sw) {
      ret = dri_screen_create(dri, false);""")
    # Handle allocation failure before dereferencing the CPU map.
    replace(P/"pan_device.h","   return (gpu_time * NSEC_PER_SEC) / dev->kmod.props.timestamp_frequency;",
            """   if (!dev->kmod.props.timestamp_frequency)
      return 0;
   return (gpu_time * NSEC_PER_SEC) / dev->kmod.props.timestamp_frequency;""")
    replace(P/"pan_device.c",'      assert(dev->tiler_heap);',
            """      if (!dev->tiler_heap)
         goto err_bo;""")
    replace(P/"pan_device.c",'   assert(dev->sample_positions);',
            """   if (!dev->sample_positions || !dev->sample_positions->ptr.cpu) {
      pthread_mutex_destroy(&dev->submit_lock);
      goto err_bo;
   }""")
    replace(P/"pan_device.c",'err_free_kmod_dev:\n   pan_kmod_dev_destroy',
            """err_bo:
   panfrost_bo_unreference(dev->sample_positions);
   panfrost_bo_unreference(dev->tiler_heap);
   panfrost_bo_cache_evict_all(dev);
   pthread_mutex_destroy(&dev->bo_cache.lock);
   util_sparse_array_finish(&dev->bo_map);
   pan_kmod_vm_destroy(dev->kmod.vm);
   dev->kmod.vm = NULL;
err_free_kmod_dev:
   dev->model = NULL;
   pan_kmod_dev_destroy""")

if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, help="verified mesa-24.3.4.tar.xz")
    parser.add_argument("out", type=Path, help="new, non-existing source directory")
    args=parser.parse_args()
    extract(args.source, args.out)
    overlay(args.out)
    print("Prepared Mesa 24.3.4 + BL8000 JM for ARM64")
