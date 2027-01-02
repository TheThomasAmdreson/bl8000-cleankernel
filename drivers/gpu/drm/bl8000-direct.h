/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_DIRECT_H
#define BL8000_DIRECT_H

#include <linux/soc/mediatek/bl8000-native.h>
#include <linux/dma-buf.h>
#include <linux/kobject.h>
#include <drm/drm_gem.h>
#include "bl8000-kms.h"

/*
 * The console is never a GEM object. Each of the two remaining indices
 * can have exactly one GEM owner, including exported and mmap references.
 * Each mapped device, prepared plane and in-flight display operation also
 * has an independent lifetime. Never take a modeset lock from a BO lock.
 */
struct bl_direct_bo {
	struct drm_gem_object gem;
	struct mutex access;
	phys_addr_t phys;
	void *pixels;
	unsigned int slot, prepared, visible;
	struct dma_buf_attachment *gpu;
	struct sg_table *mapping;
	unsigned int cpu_readers;
	bool needs_fence, cpu_writable, gpu_only;
	/* Only an explicitly armed, never CPU-mapped GBM object may
	 * retain a GPU attachment between frames. A live DMA map never
	 * coexists with a prepared or displayed framebuffer. */
	bool stream, mapped_cpu, published, pending_job, fs_job, job_ok;
	bool poisoned;
	u64 producer;
	u32 sequence;
};

struct bl_direct_counts {
	atomic_t created, freed, flushed, exports, attaches, detaches;
	atomic_t gpu_maps, gpu_unmaps, gpu_fences, cpu_reads;
	atomic_t armed, jobs, raster, sealed, accepted, faults;
};

extern struct bl_direct_counts bl_direct_counts;
extern const struct vm_operations_struct bl_direct_vm_ops;
int bl_drm_stream(struct drm_device *dev, void *data, struct drm_file *file);

int bl_direct_dumb_create(struct drm_file *file, struct drm_device *dev,
			  struct drm_mode_create_dumb *args);
int bl_direct_mmap(struct file *file, struct vm_area_struct *vma);
void bl_direct_free(struct drm_gem_object *obj);
struct bl_direct_bo *bl_direct_buffer(struct drm_framebuffer *fb);
int bl_direct_prepare_fb(struct drm_simple_display_pipe *pipe,
			 struct drm_plane_state *state);
void bl_direct_cleanup_fb(struct drm_simple_display_pipe *pipe,
			  struct drm_plane_state *state);
int bl_direct_flush(struct drm_framebuffer *fb, bool acquire);
void bl_direct_drop(struct drm_framebuffer *fb);
unsigned int bl_direct_allocated(void);
int bl_direct_pool(struct bl8000_kms *kms, struct bl8000_native_pool *out);
struct dma_buf *bl_direct_export(struct drm_device *dev,
				 struct drm_gem_object *obj, int flags);
extern const struct file_operations bl_kms_fops;
extern struct drm_driver bl_direct_driver;
extern const struct drm_simple_display_pipe_funcs bl_direct_pipe;
extern const struct drm_mode_config_funcs bl_direct_modes;
int bl_direct_init(struct drm_device *dev);
void bl_direct_registered(struct drm_device *dev);
bool bl_direct_busy(void);
int bl_direct_admit(bool active);
void bl_direct_rate_changed(void);
int bl8000_drm_scanout_commit(struct bl8000_kms *kms, struct drm_framebuffer *next);
void bl_direct_frame(void *cookie, u64 seq);
int bl_direct_enable_irq(struct drm_simple_display_pipe *pipe);
void bl_direct_disable_irq(struct drm_simple_display_pipe *pipe);
void bl_direct_receipt(struct bl8000_kms *kms, bool delivered);
#endif
