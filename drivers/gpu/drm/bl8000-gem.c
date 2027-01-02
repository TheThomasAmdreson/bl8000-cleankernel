// SPDX-License-Identifier: GPL-2.0-only
/* BL8000 primary scanout from one of two non-console reserved slots. */
#include <linux/dma-fence.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <asm/cacheflush.h>
#include <drm/drmP.h>
#include <drm/drm_auth.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_framebuffer.h>
#include "bl8000-direct.h"

static atomic_t slots[BL_NATIVE_SLOTS];
struct bl_direct_counts bl_direct_counts;

unsigned int bl_direct_allocated(void)
{
	unsigned int i, count = 0;

	for (i = 0; i < BL_NATIVE_SLOTS; ++i)
		count += !!atomic_read(&slots[i]);
	return count;
}

static bool bl_bo_valid(const struct bl_direct_bo *bo)
{
	return bo && !bo->gem.import_attach && bo->gem.size == BL_NATIVE_FRAME &&
		bo->slot < BL_NATIVE_SLOTS && atomic_read(&slots[bo->slot]) &&
		bo->pixels && bo->pixels == __va(bo->phys);
}

static void bl_bo_publish(struct bl_direct_bo *bo)
{
	/* Match the WB linear mapping held by fbdev. A scanout read never
	 * races with a second, differently attributed alias. */
	__clean_dcache_area_poc(bo->pixels, BL_NATIVE_FRAME);
	wmb();
	atomic_inc(&bl_direct_counts.flushed);
}

void bl_direct_free(struct drm_gem_object *obj)
{
	struct bl_direct_bo *bo = container_of(obj, struct bl_direct_bo, gem);
	unsigned int slot = bo->slot;

	/* These references pin GEM through the framebuffer or dma-buf. A
	 * broken lifetime must never recycle a possibly live DMA target. */
	if (WARN_ON(!bl_bo_valid(bo) || bo->gpu || bo->mapping ||
		    bo->prepared || bo->visible))
		return;
	drm_gem_object_release(obj);
	atomic_inc(&bl_direct_counts.freed);
	/* A failed GPU page-table teardown leaves this physical slot
	 * unavailable until reboot, even after the last GEM ref. */
	if (!bo->poisoned)
		atomic_xchg(&slots[slot], 0);
	kfree(bo);
}

static int bl_get_slot(const struct bl8000_native_pool *p)
{
	unsigned int i;

	if ((p->home != 0 && p->home != 2) ||
	    !IS_ALIGNED(p->base, SZ_64K) || p->base < 0x40000000ULL ||
	    p->base > 0x80000000ULL - ALIGN(BL_NATIVE_SLOTS * BL_NATIVE_FRAME, SZ_64K))
		return -EINVAL;
	/* Prefer the other main slot on the first allocation. */
	for (i = 0; i < 2; i++) {
		unsigned int slot = i ? 1 : 2 - p->home;

		if (!atomic_cmpxchg(&slots[slot], 0, 1))
			return slot;
	}
	return -ENOSPC;
}

int bl_direct_dumb_create(struct drm_file *file, struct drm_device *dev,
			  struct drm_mode_create_dumb *args)
{
	struct bl8000_native_pool pool;
	struct bl8000_kms *kms = dev->dev_private;
	struct bl_direct_bo *bo;
	int slot, ret;

	if (!drm_is_current_master(file))
		return -EACCES;
	if (args->flags || args->bpp != 32 ||
	    args->width != BL_NATIVE_WIDTH || args->height != BL_NATIVE_HEIGHT)
		return -EINVAL;
	bo = kzalloc(sizeof(*bo), GFP_KERNEL);
	if (!bo)
		return -ENOMEM;
	mutex_lock(&kms->lock);
	ret = bl_direct_pool(kms, &pool);
	if (ret)
		goto fail;
	slot = bl_get_slot(&pool);
	if (slot < 0) {
		ret = slot;
		goto fail;
	}
	bo->slot = slot;
	bo->phys = pool.base + slot * BL_NATIVE_FRAME;
	bo->pixels = __va(bo->phys);
	mutex_init(&bo->access);
	/* A former LK auxiliary image may still occupy slot 1. Sanitize
	 * the entire padded frame before creating any handle or mapping. */
	memset(bo->pixels, 0, BL_NATIVE_FRAME);
	bl_bo_publish(bo);
	drm_gem_private_object_init(dev, &bo->gem, BL_NATIVE_FRAME);
	atomic_inc(&bl_direct_counts.created);
	mutex_unlock(&kms->lock);
	args->pitch = BL_NATIVE_PITCH;
	args->size = BL_NATIVE_FRAME;
	ret = drm_gem_handle_create(file, &bo->gem, &args->handle);
	drm_gem_object_put_unlocked(&bo->gem);
	return ret;
fail:
	mutex_unlock(&kms->lock);
	kfree(bo);
	return ret;
}

const struct vm_operations_struct bl_direct_vm_ops = {
	.open = drm_gem_vm_open,
	.close = drm_gem_vm_close,
};

int bl_direct_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct drm_gem_object *obj;
	struct bl_direct_bo *bo;
	int ret;

	if (!(vma->vm_flags & VM_SHARED) || vma->vm_flags & VM_EXEC ||
	    vma->vm_end - vma->vm_start != BL_NATIVE_FRAME)
		return -EINVAL;
	ret = drm_gem_mmap(file, vma);
	if (ret)
		return ret;
	obj = vma->vm_private_data;
	bo = container_of(obj, struct bl_direct_bo, gem);
	ret = -EACCES;
	if (!bl_bo_valid(bo) || vma->vm_pgoff != drm_vma_node_start(&obj->vma_node))
		goto close;
	/* pfn comes only from the immutable checked LK reservation. Keep
	 * VM_PFNMAP and VM_DONTEXPAND; WC would alias a WB kernel mapping. */
	/* A CPU-writable dumb object is never exported. Read-only maps
	 * retain no right to upgrade via mprotect, even before export. */
	mutex_lock(&bo->access);
	if (bo->stream || ((vma->vm_flags & VM_WRITE) && bo->gpu_only)) {
		mutex_unlock(&bo->access);
		goto close;
	}
	vma->vm_flags &= ~VM_MAYEXEC;
	if (!(vma->vm_flags & VM_WRITE))
		vma->vm_flags &= ~VM_MAYWRITE;
	vma->vm_flags |= VM_DONTCOPY | VM_DONTDUMP;
	vma->vm_page_prot = vm_get_page_prot(vma->vm_flags);
	ret = remap_pfn_range(vma, vma->vm_start, PHYS_PFN(bo->phys),
			      BL_NATIVE_FRAME, vma->vm_page_prot);
	if (!ret)
		bo->mapped_cpu = true;
	if (!ret && (vma->vm_flags & VM_WRITE))
		bo->cpu_writable = true;
	mutex_unlock(&bo->access);
	if (!ret)
		return 0;
close:
	drm_gem_vm_close(vma);
	return ret;
}

struct bl_direct_bo *bl_direct_buffer(struct drm_framebuffer *fb)
{
	struct drm_gem_object *obj;
	struct bl_direct_bo *bo;

	if (!fb || fb->pitches[0] != BL_NATIVE_PITCH || fb->offsets[0])
		return NULL;
	obj = drm_gem_fb_get_obj(fb, 0);
	if (!obj || obj->dev != fb->dev || obj->dev->driver->gem_free_object_unlocked != bl_direct_free)
		return NULL;
	bo = container_of(obj, struct bl_direct_bo, gem);
	return bl_bo_valid(bo) ? bo : NULL;
}

/* Lock out new writers before the core swaps the plane state. The GPU
 * client supplies a completed input fence after dropping its attachment.
 * Ordinary CPU frames have no producer and require no external fence. */
int bl_direct_prepare_fb(struct drm_simple_display_pipe *pipe,
			 struct drm_plane_state *state)
{
	struct bl_direct_bo *bo;
	int ret = 0, fence = state->fence ? dma_fence_get_status(state->fence) : 1;

	(void)pipe;
	if (!state->fb)
		return 0;
	bo = bl_direct_buffer(state->fb);
	if (!bo)
		return -EINVAL;
	mutex_lock(&bo->access);
	if ((!bo->stream && bo->gpu) || bo->mapping || bo->cpu_readers || bo->pending_job)
		ret = -EBUSY;
	else if (bo->poisoned)
		ret = -EIO;
	else if (bo->stream && !bo->published)
		ret = -ENODATA;
	else if (!bo->stream && bo->needs_fence && !state->fence)
		ret = -ENODATA;
	else if (fence <= 0)
		ret = fence ?: -EAGAIN;
	else {
		if (bo->needs_fence && !bo->stream)
			atomic_inc(&bl_direct_counts.gpu_fences);
		bo->prepared++;
	}
	mutex_unlock(&bo->access);
	return ret;
}

void bl_direct_cleanup_fb(struct drm_simple_display_pipe *pipe,
			  struct drm_plane_state *state)
{
	struct bl_direct_bo *bo;

	(void)pipe;
	if (!state->fb)
		return;
	bo = bl_direct_buffer(state->fb);
	if (WARN_ON(!bo))
		return;
	mutex_lock(&bo->access);
	if (!WARN_ON(!bo->prepared))
		bo->prepared--;
	mutex_unlock(&bo->access);
}

/* Only cache maintenance. No CPU conversion or intermediate fbdev image.
 * The extra reference pins both old and new until a real latch receipt. */
int bl_direct_flush(struct drm_framebuffer *fb, bool acquire)
{
	struct bl_direct_bo *bo = bl_direct_buffer(fb);
	int ret = 0;

	if (!bo)
		return -EINVAL;
	mutex_lock(&bo->access);
	if ((!bo->stream && bo->gpu) || bo->mapping || bo->cpu_readers || bo->pending_job)
		ret = -EBUSY;
	else if (bo->poisoned)
		ret = -EIO;
	else if (bo->stream && !bo->published)
		ret = -ENODATA;
	else if (acquire && !bo->prepared)
		ret = -EPROTO;
	else if (!acquire && bo->needs_fence)
		ret = -EAGAIN;
	else {
		if (acquire) {
			if (bo->stream && bo->needs_fence)
				atomic_inc(&bl_direct_counts.accepted);
			drm_framebuffer_get(fb);
			bo->visible++;
			bo->needs_fence = false;
		}
		bl_bo_publish(bo);
	}
	mutex_unlock(&bo->access);
	return ret;
}

void bl_direct_drop(struct drm_framebuffer *fb)
{
	struct bl_direct_bo *bo;

	if (!fb)
		return;
	bo = bl_direct_buffer(fb);
	if (WARN_ON(!bo))
		return;
	mutex_lock(&bo->access);
	if (!WARN_ON(!bo->visible))
		bo->visible--;
	mutex_unlock(&bo->access);
	drm_framebuffer_put(fb);
}
