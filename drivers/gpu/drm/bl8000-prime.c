// SPDX-License-Identifier: GPL-2.0-only
/* Direct BL8000 export to the one local G68. No import into display. */
#include <linux/dma-mapping.h>
#include <linux/soc/mediatek/bl8000-gbm.h>
#include <linux/sync_file.h>
#include <drm/drm_auth.h>
#include <uapi/drm/bl8000_drm.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <drm/drmP.h>
#include <drm/drm_prime.h>
#include "bl8000-direct.h"

static struct bl_direct_bo *exported(struct dma_buf *buf)
{
	return container_of(buf->priv, struct bl_direct_bo, gem);
}

static bool bl_mali_owner(struct device *dev)
{
	struct device_node *np;
	struct resource regs;
	struct platform_device *pdev;
	bool ok;

	if (!dev || !dev->of_node || !dev->driver || !dev->dma_mask)
		return false;
	np = of_find_node_by_path("/mali@13000000");
	if (!np)
		return false;
	pdev = of_find_device_by_node(np);
	ok = pdev && &pdev->dev == dev && dev->of_node == np &&
		of_device_is_available(np) &&
		of_device_is_compatible(np, "mediatek,mali") &&
		of_device_is_compatible(np, "arm,mali-valhall") &&
		!of_address_to_resource(np, 0, &regs) &&
		regs.start == 0x13000000 && resource_size(&regs) == SZ_16K;
	if (pdev)
		put_device(&pdev->dev);
	of_node_put(np);
	return ok;
}

static int bl_prime_attach(struct dma_buf *buf, struct dma_buf_attachment *a)
{
	struct bl_direct_bo *bo = exported(buf);
	int ret = -EBUSY;

	if (!bl_mali_owner(a->dev) || buf->size != BL_NATIVE_FRAME)
		return -ENODEV;
	mutex_lock(&bo->access);
	if (bo->gpu_only && !bo->cpu_writable && !bo->poisoned && !bo->prepared &&
	    !bo->visible && !bo->gpu && !bo->mapping &&
	    !bo->cpu_readers && !bo->needs_fence) {
		bo->gpu = a;
		atomic_inc(&bl_direct_counts.attaches);
		ret = 0;
	}
	mutex_unlock(&bo->access);
	return ret;
}

static void bl_prime_detach(struct dma_buf *buf, struct dma_buf_attachment *a)
{
	struct bl_direct_bo *bo = exported(buf);

	mutex_lock(&bo->access);
	if (!WARN_ON(bo->gpu != a || bo->mapping)) {
		bo->gpu = NULL;
		atomic_inc(&bl_direct_counts.detaches);
	}
	mutex_unlock(&bo->access);
}

/* A Kbase UMM entry consumes sg_phys() and sg_dma_len() together.
 * Build page-aligned entries respecting both segment limits. An SG
 * mapping with a bounce buffer, translated address, or coalesced
 * lengths is not this physical display owner. */
static size_t bl_segment(phys_addr_t phys, size_t remaining, u32 maximum,
			 unsigned long boundary)
{
	size_t bytes = min_t(size_t, maximum, remaining);
	unsigned long room = boundary - ((unsigned long)phys & boundary);

	if (room < bytes)
		bytes = room + 1;
	return round_down(bytes, (size_t)PAGE_SIZE);
}

static struct sg_table *bl_prime_map(struct dma_buf_attachment *a,
				     enum dma_data_direction dir)
{
	struct bl_direct_bo *bo = exported(a->dmabuf);
	struct device *dev = a->dev;
	u32 limit = dma_get_max_seg_size(dev);
	unsigned long mask = dma_get_seg_boundary(dev);
	struct sg_table *table;
	struct scatterlist *sg;
	unsigned int i, entries = 0;
	size_t offset, bytes;
	int ret = -EBUSY, n;

	if (dir != DMA_BIDIRECTIONAL)
		return ERR_PTR(-EINVAL);
	mutex_lock(&bo->access);
	if (bo->gpu != a || bo->mapping || bo->visible || bo->prepared ||
	    bo->cpu_readers || bo->poisoned || bo->pending_job ||
	    (bo->needs_fence && !bo->stream))
		goto unlock;
	ret = -ERANGE;
	for (offset = 0; offset < BL_NATIVE_FRAME; offset += bytes) {
		bytes = bl_segment(bo->phys + offset, BL_NATIVE_FRAME - offset, limit, mask);
		if (!bytes)
			goto unlock;
		entries++;
	}
	table = kzalloc(sizeof(*table), GFP_KERNEL);
	if (!table) {
		ret = -ENOMEM;
		goto unlock;
	}
	ret = sg_alloc_table(table, entries, GFP_KERNEL);
	if (ret)
		goto free;
	offset = 0;
	for_each_sg(table->sgl, sg, entries, i) {
		phys_addr_t address = bo->phys + offset;

		bytes = bl_segment(address, BL_NATIVE_FRAME - offset, limit, mask);
		sg_set_page(sg, pfn_to_page(PHYS_PFN(address)), bytes, 0);
		offset += bytes;
	}
	ret = -EIO;
	n = dma_map_sg(dev, table->sgl, entries, dir);
	if (!n)
		goto free_sg;
	if (n != (int)entries)
		goto unmap;
	offset = 0;
	for_each_sg(table->sgl, sg, entries, i) {
		if (sg_phys(sg) != bo->phys + offset ||
		    sg_dma_address(sg) != sg_phys(sg) ||
		    sg_dma_len(sg) != sg->length ||
		    !sg->length || !IS_ALIGNED(sg->length, PAGE_SIZE) ||
		    sg->length > BL_NATIVE_FRAME - offset)
			goto unmap;
		offset += sg->length;
	}
	if (offset != BL_NATIVE_FRAME)
		goto unmap;
	table->nents = n;
	bo->mapping = table;
	bo->published = false;
	bo->job_ok = false;
	bo->fs_job = false;
	bo->needs_fence = true;
	atomic_inc(&bl_direct_counts.gpu_maps);
	mutex_unlock(&bo->access);
	return table;
unmap:
	dma_unmap_sg(dev, table->sgl, entries, dir);
free_sg:
	sg_free_table(table);
free:
	kfree(table);
unlock:
	mutex_unlock(&bo->access);
	return ERR_PTR(ret);
}

static void bl_prime_unmap(struct dma_buf_attachment *a, struct sg_table *table,
			   enum dma_data_direction dir)
{
	struct bl_direct_bo *bo = exported(a->dmabuf);

	mutex_lock(&bo->access);
	if (!WARN_ON(bo->gpu != a || !table || table != bo->mapping ||
		     dir != DMA_BIDIRECTIONAL)) {
		dma_unmap_sg(a->dev, table->sgl, table->orig_nents, dir);
		sg_free_table(table);
		kfree(table);
		bo->mapping = NULL;
		atomic_inc(&bl_direct_counts.gpu_unmaps);
	}
	mutex_unlock(&bo->access);
}

/* CPU access is via the checked GEM mapping, never a second alias on
 * the dma-buf file. dma_unmap_sg() already returned ownership to CPU
 * before detach. Never issue dma_sync_sg_* on a freed SG table. */
static int bl_cpu_begin(struct dma_buf *buf, enum dma_data_direction dir)
{
	struct bl_direct_bo *bo = exported(buf);
	int ret = -EBUSY;

	if (dir != DMA_FROM_DEVICE)
		return -EOPNOTSUPP;
	mutex_lock(&bo->access);
	if (!bo->stream && !bo->gpu && !bo->mapping && !bo->cpu_readers &&
	    !bo->prepared && !bo->visible) {
		bo->cpu_readers = 1;
		atomic_inc(&bl_direct_counts.cpu_reads);
		dma_rmb();
		ret = 0;
	}
	mutex_unlock(&bo->access);
	return ret;
}

static int bl_cpu_end(struct dma_buf *buf, enum dma_data_direction dir)
{
	struct bl_direct_bo *bo = exported(buf);
	int ret = -EINVAL;

	mutex_lock(&bo->access);
	if (dir == DMA_FROM_DEVICE && bo->cpu_readers == 1) {
		bo->cpu_readers = 0;
		ret = 0;
	}
	mutex_unlock(&bo->access);
	return ret;
}

/* Mandatory callbacks in this tree. Never expose a second CPU map. */
static void *bl_prime_no_kmap(struct dma_buf *buf, unsigned long index)
{
	return NULL;
}

static int bl_prime_no_mmap(struct dma_buf *buf, struct vm_area_struct *vma)
{
	return -EOPNOTSUPP;
}

static const struct dma_buf_ops bl_direct_ops = {
	.attach = bl_prime_attach,
	.detach = bl_prime_detach,
	.map_dma_buf = bl_prime_map,
	.unmap_dma_buf = bl_prime_unmap,
	.begin_cpu_access = bl_cpu_begin,
	.end_cpu_access = bl_cpu_end,
	.map = bl_prime_no_kmap,
	.mmap = bl_prime_no_mmap,
	.release = drm_gem_dmabuf_release,
};

struct dma_buf *bl_direct_export(struct drm_device *dev,
				 struct drm_gem_object *obj, int flags)
{
	DEFINE_DMA_BUF_EXPORT_INFO(info);
	struct bl_direct_bo *bo;
	struct dma_buf *buf;

	if (!bl8000_native_requested() || obj->dev != dev || obj->import_attach ||
	    obj->size != BL_NATIVE_FRAME || dev->driver->gem_free_object_unlocked != bl_direct_free)
		return ERR_PTR(-EINVAL);
	bo = container_of(obj, struct bl_direct_bo, gem);
	mutex_lock(&bo->access);
	if (bo->cpu_writable || bo->prepared || bo->visible ||
	    bo->cpu_readers || bo->gpu || bo->mapping || bo->needs_fence) {
		mutex_unlock(&bo->access);
		return ERR_PTR(-EBUSY);
	}
	/* A failed export can be retried but an already selected GPU
	 * slot must never acquire a writable CPU mapping. */
	bo->gpu_only = true;
	mutex_unlock(&bo->access);
	info.ops = &bl_direct_ops;
	info.size = obj->size;
	info.flags = flags;
	info.priv = obj;
	buf = drm_gem_dmabuf_export(dev, &info);
	if (!IS_ERR(buf))
		atomic_inc(&bl_direct_counts.exports);
	return buf;
}

/*
 * Continuous GL uses the JM driver's existing external-resource lifecycle
 * with per-job mappings. Normal DMA-BUFs and the 0.15 PRIME test retain
 * their original lifetime. The stream bit is immutable after export.
 */
bool bl8000_stream_buffer(struct dma_buf *buf)
{
	return buf && buf->ops == &bl_direct_ops && READ_ONCE(exported(buf)->stream);
}

/* Mesa serializes a hardware atom (1) and its data-dependent kernel
 * sync_file trigger (2). Capture the timeline before atom 2 is submitted.
 * A previous job or a fence supplied by another context cannot match. */
int bl8000_stream_job(struct dma_buf *buf, u64 timeline, u32 seq, bool fragment)
{
	struct bl_direct_bo *bo;
	int ret = -EBUSY;

	if (!bl8000_stream_buffer(buf))
		return 0;
	bo = exported(buf);
	mutex_lock(&bo->access);
	if (!bo->poisoned && !bo->visible && !bo->prepared && bo->gpu &&
	    bo->mapping && !bo->pending_job && !bo->published && timeline && seq &&
	    (!bo->producer || (bo->producer == timeline && seq > bo->sequence))) {
		bo->pending_job = true;
		bo->producer = timeline;
		bo->sequence = seq;
		bo->fs_job = fragment;
		bo->job_ok = false;
		atomic_inc(&bl_direct_counts.jobs);
		ret = 0;
	}
	mutex_unlock(&bo->access);
	return ret;
}

void bl8000_stream_done(struct dma_buf *buf, bool ok)
{
	struct bl_direct_bo *bo;

	if (!bl8000_stream_buffer(buf))
		return;
	bo = exported(buf);
	mutex_lock(&bo->access);
	bo->job_ok = bo->pending_job && ok && bo->mapping && !bo->poisoned;
	bo->pending_job = false;
	if (!bo->job_ok)
		atomic_inc(&bl_direct_counts.faults);
	else if (bo->fs_job)
		atomic_inc(&bl_direct_counts.raster);
	mutex_unlock(&bo->access);
}

void bl8000_stream_fault(struct dma_buf *buf)
{
	struct bl_direct_bo *bo;

	if (!bl8000_stream_buffer(buf))
		return;
	bo = exported(buf);
	mutex_lock(&bo->access);
	bo->poisoned = true;
	bo->published = false;
	atomic_inc(&bl_direct_counts.faults);
	mutex_unlock(&bo->access);
}

static int bl_stream_transition(struct bl_direct_bo *bo, unsigned int op,
				u64 context, u32 seq, int status)
{
	if (bo->poisoned)
		return -EIO;
	if (bo->prepared || bo->visible || bo->cpu_readers || bo->mapped_cpu)
		return -EBUSY;
	if (op == BL8000_STREAM_ARM) {
		if (bo->gpu_only || bo->stream || bo->mapping || bo->gpu ||
		    bo->cpu_writable || bo->needs_fence)
			return -EBUSY;
		bo->stream = true;
		atomic_inc(&bl_direct_counts.armed);
		return 0;
	}
	if (op != BL8000_STREAM_PUBLISH || !bo->stream || !bo->gpu ||
	    !bo->gpu_only || !bo->needs_fence)
		return -EINVAL;
	if (bo->published || !context || !seq ||
	    context != bo->producer || seq != bo->sequence)
		return -ESTALE;
	if (status < 0)
		return status;
	if (!status || bo->pending_job || bo->mapping)
		return -EAGAIN;
	if (!bo->job_ok || !bo->fs_job)
		return -EIO;
	bo->published = true;
	atomic_inc(&bl_direct_counts.sealed);
	atomic_inc(&bl_direct_counts.gpu_fences);
	return 0;
}

int bl_drm_stream(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct drm_bl8000_stream *request = data;
	struct drm_gem_object *obj;
	struct bl_direct_bo *bo;
	struct dma_fence *f = NULL;
	int ret;

	if (!bl8000_native_requested() || !drm_is_current_master(file) ||
	    !capable(CAP_SYS_ADMIN))
		return -EACCES;
	if (request->reserved || !request->handle)
		return -EINVAL;

	switch (request->op) {
	case BL8000_STREAM_ARM:
		if (request->fence_fd != -1)
			return -EINVAL;
		break;
	case BL8000_STREAM_PUBLISH:
		if (request->fence_fd < 0)
			return -EBADF;
		f = sync_file_get_fence(request->fence_fd);
		if (!f)
			return -EINVAL;
		break;
	default:
		return -EINVAL;
	}
	obj = drm_gem_object_lookup(file, request->handle);
	ret = -ENOENT;
	if (!obj)
		goto out;
	if (obj->dev != dev || obj->import_attach || obj->size != BL_NATIVE_FRAME ||
	    dev->driver->gem_free_object_unlocked != bl_direct_free) {
		ret = -EINVAL;
		goto put;
	}
	bo = container_of(obj, struct bl_direct_bo, gem);
	mutex_lock(&bo->access);
	ret = bl_stream_transition(bo, request->op, f ? f->context : 0,
				   f ? f->seqno : 0, f ? dma_fence_get_status(f) : 0);
	mutex_unlock(&bo->access);
put:
	drm_gem_object_put_unlocked(obj);
out:
	dma_fence_put(f);
	return ret;
}
