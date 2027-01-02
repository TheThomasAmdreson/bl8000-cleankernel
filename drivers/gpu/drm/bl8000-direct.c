// SPDX-License-Identifier: GPL-2.0-only
/*
 * BL8000, direct OVL0_2L scanout. Keep the legacy emulated card and
 * these mode/commit functions disjoint throughout a boot. No fbdev
 * copy, software event, interpolated vblank or arbitrary DMA import.
 */
#include <linux/dma-fence.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/soc/mediatek/bl8000-display.h>
#include <drm/drmP.h>
#include <drm/drm_atomic.h>
#include <uapi/drm/bl8000_drm.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_crtc_helper.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_prime.h>
#include <drm/drm_vblank.h>
#include "bl8000-direct.h"

static int direct_dirty(struct drm_framebuffer *fb, struct drm_file *file,
			unsigned int flags, unsigned int color,
			struct drm_clip_rect *clips, unsigned int n)
{
	/* A cache publish does not change the selected slot. It cannot
	 * increment any of the presentation or vblank counters. */
	return flags ? -EINVAL : bl_direct_flush(fb, false);
}

static const struct drm_framebuffer_funcs direct_fb_funcs = {
	.destroy = drm_gem_fb_destroy,
	.create_handle = drm_gem_fb_create_handle,
	.dirty = direct_dirty,
};

static struct drm_framebuffer *direct_fb_create(struct drm_device *dev,
			struct drm_file *file, const struct drm_mode_fb_cmd2 *cmd)
{
	unsigned int i;

	if (cmd->width != BL_NATIVE_WIDTH || cmd->height != BL_NATIVE_HEIGHT ||
	    cmd->pixel_format != DRM_FORMAT_XRGB8888 || cmd->flags ||
	    cmd->modifier[0] != DRM_FORMAT_MOD_LINEAR || cmd->offsets[0] ||
	    !cmd->handles[0] || cmd->pitches[0] != BL_NATIVE_PITCH)
		return ERR_PTR(-EINVAL);
	for (i = 1; i < ARRAY_SIZE(cmd->handles); ++i)
		if (cmd->handles[i] || cmd->pitches[i] || cmd->offsets[i] || cmd->modifier[i])
			return ERR_PTR(-EINVAL);
	return drm_gem_fb_create_with_funcs(dev, file, cmd, &direct_fb_funcs);
}

static enum drm_mode_status direct_mode_valid(struct drm_crtc *crtc,
					       const struct drm_display_mode *mode)
{
	struct bl8000_kms *kms = crtc->dev->dev_private;

	if (mode->clock != kms->mode.clock || !drm_mode_equal(mode, &kms->mode))
		return MODE_BAD;
	return MODE_OK;
}

const struct drm_simple_display_pipe_funcs bl_direct_pipe = {
	.mode_valid = direct_mode_valid,
	.prepare_fb = bl_direct_prepare_fb,
	.cleanup_fb = bl_direct_cleanup_fb,
	.enable_vblank = bl_direct_enable_irq,
	.disable_vblank = bl_direct_disable_irq,
};

static int direct_check(struct drm_device *dev, struct drm_atomic_state *state)
{
	struct drm_crtc *crtc;
	struct drm_crtc_state *cs;
	struct drm_plane *plane;
	struct drm_plane_state *ps;
	int ret, i;

	if (state->async_update || state->legacy_cursor_update)
		return -EINVAL;
	ret = drm_atomic_helper_check(dev, state);
	if (ret)
		return ret;
	for_each_new_plane_in_state(state, plane, ps, i) {
		if (!ps->fb)
			continue;
		if (!ps->crtc || !bl_direct_buffer(ps->fb) ||
		    ps->src_x || ps->src_y || ps->crtc_x || ps->crtc_y ||
		    ps->src_w != (BL_NATIVE_WIDTH << 16) ||
		    ps->src_h != (BL_NATIVE_HEIGHT << 16) ||
		    ps->crtc_w != BL_NATIVE_WIDTH || ps->crtc_h != BL_NATIVE_HEIGHT)
			return -EINVAL;
	}
	for_each_new_crtc_in_state(state, crtc, cs, i) {
		if (cs->enable && (bl8000_display_ready() ||
		    direct_mode_valid(crtc, &cs->mode) != MODE_OK))
			return -EINVAL;
		ret = bl_direct_admit(cs->active);
		if (ret)
			return ret;
		cs->no_vblank = false;
	}
	return 0;
}

/* A producer error must not be converted to success by waiting on an
 * already signalled fence. DMA export here is explicit-sync only. The
 * standard nonblocking entry never sleeps waiting for the producer. */
static int direct_commit(struct drm_device *dev, struct drm_atomic_state *state,
			 bool nonblock)
{
	struct drm_plane *plane;
	struct drm_plane_state *ps;
	int i;

	for_each_new_plane_in_state(state, plane, ps, i) {
		struct dma_fence *fence = ps->fence;
		long left;
		int status;

		if (!fence)
			continue;
		status = dma_fence_get_status(fence);
		if (!status) {
			if (nonblock)
				return -EBUSY;
			left = dma_fence_wait_timeout(fence, true, msecs_to_jiffies(1000));
			if (left <= 0)
				return left ? (int)left : -ETIMEDOUT;
			status = dma_fence_get_status(fence);
		}
		if (status <= 0)
			return status ?: -EIO;
	}
	{
		struct drm_crtc *crtc;
		struct drm_crtc_state *cs;

		for_each_new_crtc_in_state(state, crtc, cs, i) {
			int ret = bl_direct_admit(cs->active);

			if (ret)
				return ret;
		}
	}
	return drm_atomic_helper_commit(dev, state, nonblock);
}

const struct drm_mode_config_funcs bl_direct_modes = {
	.fb_create = direct_fb_create,
	.atomic_check = direct_check,
	.atomic_commit = direct_commit,
};

/* The helper has already swapped the software state when its hardware
 * tail runs. Complete the helper's internal waiter and error any output
 * fence, but cancel the reserved userspace event. Never report a flip
 * for an unconfirmed physical frame. drm_event_cancel_free takes the
 * event lock and returns the reservation if the file is still open. */
static void direct_cancel(struct drm_device *dev, struct drm_pending_event *e,
			  int error)
{
	if (e->fence) {
		dma_fence_set_error(e->fence, error);
		dma_fence_signal(e->fence);
	}
	if (e->completion) {
		complete_all(e->completion);
		e->completion_release(e->completion);
		e->completion = NULL;
	}
	drm_event_cancel_free(dev, e);
}

static void direct_tail(struct drm_atomic_state *state)
{
	struct drm_device *dev = state->dev;
	struct bl8000_kms *kms = dev->dev_private;
	struct drm_crtc *crtc = &kms->pipe.crtc;
	struct drm_crtc_state *cs = drm_atomic_get_new_crtc_state(state, crtc);
	struct drm_plane_state *ps;
	struct drm_pending_vblank_event *e;
	unsigned long flags;
	bool user;
	int ret = 0;

	/* 4.19 checks drm_crtc_vblank_get() at the end of its CRTC
	 * disable callback. Complete the home switch while DSI can
	 * still acknowledge it, then turn vblank off before the
	 * helper tests it. A live modeset has the same boundary.
	 * Never retry a failed handback during the enable half. */
	if (cs && (!cs->active || drm_atomic_crtc_needs_modeset(cs))) {
		mutex_lock(&kms->lock);
		if (kms->front)
			ret = bl8000_drm_scanout_commit(kms, NULL);
		else if (!cs->active && cs->event)
			ret = -ENOLINK;
		mutex_unlock(&kms->lock);
	}
	/* The common helpers already waited on fences and dependencies.
	 * The single plane and the fixed CRTC commit as one transaction. */
	drm_atomic_helper_commit_modeset_disables(dev, state);
	drm_atomic_helper_commit_planes(dev, state, 0);
	drm_atomic_helper_commit_modeset_enables(dev, state);
	if (cs) {
		mutex_lock(&kms->lock);
		ps = drm_atomic_get_new_plane_state(state, &kms->pipe.plane);
		e = cs->event;
		cs->event = NULL;
		if (!ret && cs->active) {
			if (!ps || !ps->fb)
				ret = -EINVAL;
			else
				ret = bl8000_drm_scanout_commit(kms, ps->fb);
		}
		if (e && ret) {
			spin_lock_irqsave(&dev->event_lock, flags);
			user = !!e->base.file_priv;
			spin_unlock_irqrestore(&dev->event_lock, flags);
			direct_cancel(dev, &e->base, ret);
			if (user)
				bl_direct_receipt(kms, false);
		} else if (e) {
			/* drm_crtc_send_vblank_event takes sequence and timestamp
			 * from the DSI-driven counter. Only after full readback. */
			spin_lock_irqsave(&dev->event_lock, flags);
			/* The helper also allocates completion-only events for
			 * commits without PAGE_FLIP_EVENT. Do not count them. */
			user = !!e->base.file_priv;
			drm_crtc_send_vblank_event(crtc, e);
			spin_unlock_irqrestore(&dev->event_lock, flags);
			if (user)
				bl_direct_receipt(kms, true);
		}
		mutex_unlock(&kms->lock);
		if (ret)
			pr_err_ratelimited("BL8000 native commit failed (%d), inspect display status\n", ret);
	}
	drm_atomic_helper_commit_hw_done(state);
	drm_atomic_helper_cleanup_planes(dev, state);
}

static const struct drm_mode_config_helper_funcs direct_helpers = {
	.atomic_commit_tail = direct_tail,
};

static void direct_lastclose(struct drm_device *dev)
{
	struct bl8000_kms *kms = dev->dev_private;

	drm_atomic_helper_shutdown(dev);
	/* Drain even an interrupted userspace release. No second home
	 * write is attempted on an uncertain controller. */
	mutex_lock(&kms->lock);
	if (kms->front && bl_direct_busy())
		bl8000_drm_scanout_commit(kms, NULL);
	mutex_unlock(&kms->lock);
}

static const struct drm_ioctl_desc bl_native_ioctls[] = {
	DRM_IOCTL_DEF_DRV(BL8000_STREAM, bl_drm_stream, DRM_MASTER | DRM_ROOT_ONLY),
};

struct drm_driver bl_direct_driver = {
	.driver_features = DRIVER_MODESET | DRIVER_GEM | DRIVER_ATOMIC |
			   DRIVER_PRIME | DRIVER_SYNCOBJ,
	.ioctls = bl_native_ioctls,
	.num_ioctls = ARRAY_SIZE(bl_native_ioctls),
	.fops = &bl_kms_fops,
	.lastclose = direct_lastclose,
	.gem_free_object_unlocked = bl_direct_free,
	.gem_vm_ops = &bl_direct_vm_ops,
	.dumb_create = bl_direct_dumb_create,
	.dumb_map_offset = drm_gem_dumb_map_offset,
	.dumb_destroy = drm_gem_dumb_destroy,
	.prime_handle_to_fd = drm_gem_prime_handle_to_fd,
	.gem_prime_export = bl_direct_export,
	.name = "bl8000-mt6877",
	.desc = "BL8000 DSI0 direct scanout",
	.date = "20261231",
	.major = 0,
	.minor = 16,
};

int bl_direct_init(struct drm_device *dev)
{
	struct bl8000_kms *kms = dev->dev_private;
	int ret;

	dev->mode_config.helper_private = &direct_helpers;
	ret = drm_vblank_init(dev, 1);
	if (ret)
		return ret;
	drm_crtc_vblank_reset(&kms->pipe.crtc);
	/* The embedded DSI owner manages the IRQ itself. No generic
	 * drm_irq_install or user-callable control of the physical line. */
	dev->irq_enabled = true;
	return 0;
}
