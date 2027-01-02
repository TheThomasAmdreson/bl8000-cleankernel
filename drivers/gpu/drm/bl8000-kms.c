// SPDX-License-Identifier: GPL-2.0-only
/*
 * BL8000: one verified KMS mode at a time on the live LK display path.
 * The default software path maps private CPU-backed GEM objects only.
 * A dedicated boot selects bl8000-direct.c before DRM registration.
 * One driver owns the card for the full lifetime of the boot.
 */
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/soc/mediatek/bl8000-display.h>

#include <drm/drmP.h>
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_crtc_helper.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_simple_kms_helper.h>

#define BL_KMS_WIDTH	1080U
#define BL_KMS_HEIGHT	2460U
#define BL_KMS_PITCH	(BL_KMS_WIDTH * 4U)
#define BL_KMS_SIZE	PAGE_ALIGN(BL_KMS_PITCH * BL_KMS_HEIGHT)

#include "bl8000-kms.h"
#ifdef CONFIG_DRM_BL8000_NATIVE
#include "bl8000-direct.h"
#endif

struct bl8000_buffer {
	struct drm_gem_object gem;
	void *pixels;
};

/* Built-in only, with the same lifetime as the sole physical fbdev. */
static DEFINE_MUTEX(bl_register_lock);
static struct drm_device *bl_device;

/* Count the whole lifetime of each file, including first open and the
 * atomic shutdown performed synchronously by drm_release() on last close.
 * A console rate change never races an open Weston client or a pending
 * open. Do not wait on the rate lock under the DRM core's open mutex.
 */
static DEFINE_MUTEX(bl_access);
static unsigned int bl_files;
static bool bl_unconfirmed;
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
static bool bl_pm_active;
static struct drm_atomic_state *bl_pm_state;
#endif

static void bl_file_put(void)
{
	mutex_lock(&bl_access);
	bl_files--;
	mutex_unlock(&bl_access);
}

static int bl_open(struct inode *inode, struct file *file)
{
	int ret;

	if (!mutex_trylock(&bl_access))
		return -EBUSY;
	if (bl_unconfirmed) {
		mutex_unlock(&bl_access);
		return -EIO;
	}
#ifdef CONFIG_DRM_BL8000_NATIVE
	if (bl8000_native_panel_dark()) {
		mutex_unlock(&bl_access);
		return -EHOSTDOWN;
	}
	if (bl8000_native_requested() && !capable(CAP_SYS_ADMIN)) {
		mutex_unlock(&bl_access);
		return -EACCES;
	}
#endif
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
	if (bl_pm_active || bl8000_display_ready()) {
		mutex_unlock(&bl_access);
		return -EBUSY;
	}
#endif
	bl_files++;
	mutex_unlock(&bl_access);
	ret = drm_open(inode, file);
	if (ret)
		bl_file_put();
	return ret;
}

static int bl_release(struct inode *inode, struct file *file)
{
	int ret = drm_release(inode, file);

	bl_file_put();
	return ret;
}

int bl8000_kms_rate_begin(void)
{
	if (!mutex_trylock(&bl_access))
		return -EBUSY;
#ifdef CONFIG_DRM_BL8000_NATIVE
	if (bl8000_native_requested() && (bl_direct_busy() || bl_direct_allocated())) {
		mutex_unlock(&bl_access);
		return -EBUSY;
	}
#endif
	if (bl_files) {
		mutex_unlock(&bl_access);
		return -EBUSY;
	}
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
	if (bl_pm_active || bl8000_display_ready()) {
		mutex_unlock(&bl_access);
		return -EBUSY;
	}
#endif
	return 0;
}

/* Called after dropping the framebuffer and DSI locks. Reprobe both the
 * preferred mode and the connector cache before allowing a new open.
 */
int bl8000_kms_rate_end(bool changed, bool blocked)
{
	struct drm_device *dev = bl_device;
	struct drm_display_mode mode = { };
	struct bl8000_kms *kms;
	int count, ret = 0;

	lockdep_assert_held(&bl_access);
	if (blocked)
		bl_unconfirmed = true;
#ifdef CONFIG_DRM_BL8000_NATIVE
	if (dev && (blocked || changed) && bl8000_native_requested())
		bl_direct_rate_changed();
#endif
	if (dev && changed && !bl_unconfirmed) {
		kms = dev->dev_private;
		if (bl8000_display_mode(&mode)) {
			bl_unconfirmed = true;
			ret = -ENOLINK;
		} else {
			mode.type = DRM_MODE_TYPE_DRIVER |
				    DRM_MODE_TYPE_PREFERRED;
			drm_mode_set_name(&mode);
			mutex_lock(&dev->mode_config.mutex);
			kms->mode = mode;
			count = drm_helper_probe_single_connector_modes(&kms->connector,
								 BL_KMS_WIDTH, BL_KMS_HEIGHT);
			/* One fixed connector and exactly one preferred mode. A
			 * failed reprobe must not leave a stale mode accessible. */
			if (count != 1) {
				bl_unconfirmed = true;
				ret = -ESTALE;
			}
			mutex_unlock(&dev->mode_config.mutex);
		}
	}
	mutex_unlock(&bl_access);
	return ret;
}

static void bl_buffer_free(struct drm_gem_object *obj)
{
	struct bl8000_buffer *buf;

	buf = container_of(obj, struct bl8000_buffer, gem);
	drm_gem_object_release(obj);
	vfree(buf->pixels);
	kfree(buf);
}

/* No contiguous allocation or DMA address is needed for a CPU copy. */
static int bl_dumb_create(struct drm_file *file, struct drm_device *dev,
			  struct drm_mode_create_dumb *args)
{
	struct bl8000_buffer *buf;
	int ret;

	if (args->flags || args->bpp != 32 || args->width != BL_KMS_WIDTH ||
	    args->height != BL_KMS_HEIGHT)
		return -EINVAL;

	buf = kzalloc(sizeof(*buf), GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	buf->pixels = vmalloc_user(BL_KMS_SIZE);
	if (!buf->pixels) {
		kfree(buf);
		return -ENOMEM;
	}
	drm_gem_private_object_init(dev, &buf->gem, BL_KMS_SIZE);
	args->pitch = BL_KMS_PITCH;
	args->size = BL_KMS_SIZE;
	ret = drm_gem_handle_create(file, &buf->gem, &args->handle);
	drm_gem_object_put_unlocked(&buf->gem);
	return ret;
}

static const struct vm_operations_struct bl_vm_ops = {
	.open = drm_gem_vm_open,
	.close = drm_gem_vm_close,
};

static int bl_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct drm_gem_object *obj;
	struct bl8000_buffer *buf;
	int ret;

#ifdef CONFIG_DRM_BL8000_NATIVE
	if (bl8000_native_requested())
		return bl_direct_mmap(file, vma);
#endif
	if (!(vma->vm_flags & VM_SHARED) || (vma->vm_flags & VM_EXEC))
		return -EINVAL;
	/* Exact fake offset, size and file access are checked by GEM. */
	ret = drm_gem_mmap(file, vma);
	if (ret)
		return ret;
	obj = vma->vm_private_data;
	if (obj->import_attach || obj->size != BL_KMS_SIZE) {
		ret = -EINVAL;
		goto close;
	}

	buf = container_of(obj, struct bl8000_buffer, gem);
	/* These are ordinary cached pages, never device PFNs or DMA memory. */
	vma->vm_flags &= ~(VM_IO | VM_PFNMAP | VM_MAYEXEC);
	vma->vm_page_prot = vm_get_page_prot(vma->vm_flags);
	vma->vm_pgoff = 0;
	ret = remap_vmalloc_range(vma, buf->pixels, 0);
	if (!ret)
		return 0;
close:
	drm_gem_vm_close(vma);
	return ret;
}

const struct file_operations bl_kms_fops = {
	.owner = THIS_MODULE,
	.open = bl_open,
	.release = bl_release,
	.unlocked_ioctl = drm_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = drm_compat_ioctl,
#endif
	.poll = drm_poll,
	.read = drm_read,
	.llseek = noop_llseek,
	.mmap = bl_mmap,
};

static int bl_present(struct drm_framebuffer *fb)
{
	struct drm_gem_object *obj = drm_gem_fb_get_obj(fb, 0);
	struct bl8000_buffer *buf;

	if (!obj || obj->import_attach || obj->size != BL_KMS_SIZE)
		return -EINVAL;
	buf = container_of(obj, struct bl8000_buffer, gem);
	return bl8000_display_present(buf->pixels, obj->size, fb->pitches[0]);
}

/* The 4.19 DIRTYFB ioctl checks DRM_MASTER and pins fb for this callback. */
static int bl_dirty(struct drm_framebuffer *fb, struct drm_file *file,
		    unsigned int flags, unsigned int color,
		    struct drm_clip_rect *clips, unsigned int num_clips)
{
	struct bl8000_kms *kms = fb->dev->dev_private;
	int ret = 0;

	mutex_lock(&kms->lock);
	if (kms->front == fb) {
		ret = bl_present(fb);
		if (ret) {
			kms->front = NULL;
			bl8000_display_restore();
		}
	}
	mutex_unlock(&kms->lock);
	if (ret)
		drm_framebuffer_put(fb);
	return ret;
}

static const struct drm_framebuffer_funcs bl_fb_funcs = {
	.destroy = drm_gem_fb_destroy,
	.create_handle = drm_gem_fb_create_handle,
	.dirty = bl_dirty,
};

static struct drm_framebuffer *
bl_fb_create(struct drm_device *dev, struct drm_file *file,
	     const struct drm_mode_fb_cmd2 *cmd)
{
	/* Bound dimensions before the helper's 32-bit minimum-size check. */
	if (cmd->width != BL_KMS_WIDTH || cmd->height != BL_KMS_HEIGHT ||
	    cmd->pixel_format != DRM_FORMAT_XRGB8888 ||
	    cmd->flags ||
	    cmd->modifier[0] != DRM_FORMAT_MOD_LINEAR || cmd->offsets[0] ||
	    cmd->pitches[0] != BL_KMS_PITCH)
		return ERR_PTR(-EINVAL);

	return drm_gem_fb_create_with_funcs(dev, file, cmd, &bl_fb_funcs);
}

static enum drm_mode_status
bl_mode_valid(struct drm_crtc *crtc, const struct drm_display_mode *mode)
{
	struct bl8000_kms *kms = crtc->dev->dev_private;

	/* drm_mode_equal alone compares clocks rounded to picoseconds. */
	if (mode->clock != kms->mode.clock || !drm_mode_equal(mode, &kms->mode))
		return MODE_BAD;
	return MODE_OK;
}

static int bl_plane_check(const struct drm_plane_state *plane)
{
	if (plane->src_x || plane->src_y || plane->crtc_x || plane->crtc_y ||
	    plane->src_w != (BL_KMS_WIDTH << 16) ||
	    plane->src_h != (BL_KMS_HEIGHT << 16) ||
	    plane->crtc_w != BL_KMS_WIDTH || plane->crtc_h != BL_KMS_HEIGHT)
		return -EINVAL;
	return 0;
}

/* The caller holds no fbdev locks. Do not blank, unprepare or reset DSI. */
static void bl_restore(struct bl8000_kms *kms)
{
	struct drm_framebuffer *old;

	mutex_lock(&kms->lock);
	old = kms->front;
	kms->front = NULL;
	if (old)
		bl8000_display_restore();
	mutex_unlock(&kms->lock);
	if (old)
		drm_framebuffer_put(old);
}

static void bl_disable(struct drm_simple_display_pipe *pipe)
{
	/* A modeset that keeps the CRTC active is followed by a new update. */
	if (!pipe->crtc.state->active)
		bl_restore(pipe->crtc.dev->dev_private);
}

static void bl_update(struct drm_simple_display_pipe *pipe,
		      struct drm_plane_state *old_state)
{
	struct bl8000_kms *kms = pipe->crtc.dev->dev_private;
	struct drm_framebuffer *fb = pipe->plane.state->fb;
	struct drm_framebuffer *old;
	int ret;

	if (!pipe->crtc.state->active || !fb)
		return;

	mutex_lock(&kms->lock);
	old = kms->front;
	ret = bl_present(fb);
	if (!ret) {
		drm_framebuffer_get(fb);
		kms->front = fb;
	} else {
		/* Do not leave an old handle eligible for later DIRTYFB. */
		kms->front = NULL;
		bl8000_display_restore();
	}
	mutex_unlock(&kms->lock);
	if (old)
		drm_framebuffer_put(old);
	if (ret)
		pr_err_ratelimited("bl8000-kms: present failed: %d\n", ret);
}

static const struct drm_simple_display_pipe_funcs bl_pipe_funcs = {
	.mode_valid = bl_mode_valid,
	.update = bl_update,
	.disable = bl_disable,
	.prepare_fb = drm_gem_fb_simple_display_pipe_prepare_fb,
};

static int bl_atomic_check(struct drm_device *dev,
			   struct drm_atomic_state *state)
{
	struct drm_crtc *crtc;
	struct drm_crtc_state *cs;
	struct drm_plane *plane;
	struct drm_plane_state *ps;
	int i, ret;

	ret = drm_atomic_helper_check(dev, state);
	if (ret)
		return ret;

	/* Simple KMS skips its plane check when the plane is off screen. */
	for_each_new_plane_in_state(state, plane, ps, i)
		if (ps->fb && bl_plane_check(ps))
			return -EINVAL;

	for_each_new_crtc_in_state(state, crtc, cs, i) {
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
		if (cs->enable && (READ_ONCE(bl_unconfirmed) ||
				   bl8000_display_ready()))
			return -EIO;
#endif
		/* Even a clock change lost in mode_equal() is unsupported. */
		if (cs->enable && bl_mode_valid(crtc, &cs->mode) != MODE_OK)
			return -EINVAL;
		/* commit_tail delivers events after updates, without an IRQ. */
		cs->no_vblank = true;
	}
	return 0;
}

static const struct drm_mode_config_funcs bl_mode_funcs = {
	.fb_create = bl_fb_create,
	.atomic_check = bl_atomic_check,
	.atomic_commit = drm_atomic_helper_commit,
};

static int bl_get_modes(struct drm_connector *connector)
{
	struct bl8000_kms *kms = connector->dev->dev_private;
	struct drm_display_mode *mode;

	mode = drm_mode_duplicate(connector->dev, &kms->mode);
	if (!mode)
		return 0;
	drm_mode_probed_add(connector, mode);
	return 1;
}

static enum drm_connector_status
bl_detect(struct drm_connector *connector, bool force)
{
	return connector_status_connected;
}

static const struct drm_connector_helper_funcs bl_connector_helpers = {
	.get_modes = bl_get_modes,
};

static const struct drm_connector_funcs bl_connector_funcs = {
	.reset = drm_atomic_helper_connector_reset,
	.detect = bl_detect,
	.fill_modes = drm_helper_probe_single_connector_modes,
	.destroy = drm_connector_cleanup,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

static void bl_lastclose(struct drm_device *dev)
{
	/*
	 * Atomic shutdown detaches connectors and planes and drops their
	 * framebuffers. The physical display stays on.
	 */
	drm_atomic_helper_shutdown(dev);
	bl_restore(dev->dev_private);
}

static struct drm_driver bl_driver = {
	.driver_features = DRIVER_MODESET | DRIVER_GEM | DRIVER_ATOMIC,
	.fops = &bl_kms_fops,
	.lastclose = bl_lastclose,
	.gem_free_object_unlocked = bl_buffer_free,
	.gem_vm_ops = &bl_vm_ops,
	.dumb_create = bl_dumb_create,
	.dumb_map_offset = drm_gem_dumb_map_offset,
	.dumb_destroy = drm_gem_dumb_destroy,
	.name = "bl8000-lk",
	.desc = "BL8000 main LCD",
	.date = "20261226",
	.major = 0,
	.minor = 6,
	.patchlevel = 0,
};

static int bl_register(struct device *parent)
{
	static const u32 formats[] = { DRM_FORMAT_XRGB8888 };
	const struct drm_simple_display_pipe_funcs *pipe = &bl_pipe_funcs;
	const struct drm_mode_config_funcs *modes = &bl_mode_funcs;
	struct drm_driver *driver = &bl_driver;
	struct bl8000_kms *kms;
	struct drm_device *dev;
	int ret;

	if (!parent)
		return -ENODEV;
	kms = kzalloc(sizeof(*kms), GFP_KERNEL);
	if (!kms)
		return -ENOMEM;
	ret = bl8000_display_mode(&kms->mode);
	if (ret)
		goto free;
	if (kms->mode.hdisplay != BL_KMS_WIDTH ||
	    kms->mode.vdisplay != BL_KMS_HEIGHT || kms->mode.clock <= 0) {
		ret = -EINVAL;
		goto free;
	}
	kms->mode.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;
	drm_mode_set_name(&kms->mode);
	mutex_init(&kms->lock);

#ifdef CONFIG_DRM_BL8000_NATIVE
	if (bl8000_native_requested()) {
		driver = &bl_direct_driver;
		pipe = &bl_direct_pipe;
		modes = &bl_direct_modes;
	}
#endif
	dev = drm_dev_alloc(driver, parent);
	if (IS_ERR(dev)) {
		ret = PTR_ERR(dev);
		goto free;
	}
	dev->dev_private = kms;
	drm_mode_config_init(dev);
	dev->mode_config.funcs = modes;
	dev->mode_config.min_width = BL_KMS_WIDTH;
	dev->mode_config.max_width = BL_KMS_WIDTH;
	dev->mode_config.min_height = BL_KMS_HEIGHT;
	dev->mode_config.max_height = BL_KMS_HEIGHT;
	dev->mode_config.preferred_depth = 24;
	drm_connector_helper_add(&kms->connector, &bl_connector_helpers);
	ret = drm_connector_init(dev, &kms->connector, &bl_connector_funcs,
				 DRM_MODE_CONNECTOR_DSI);
	if (ret)
		goto cleanup;
	kms->connector.status = connector_status_connected;
	kms->connector.display_info.width_mm = kms->mode.width_mm;
	kms->connector.display_info.height_mm = kms->mode.height_mm;
	/* In 4.19 simple KMS has no format_mod_supported hook. Supplying
	 * modifiers would publish an IN_FORMATS blob with an empty mask.
	 * Advertise only implicit linear XRGB, checked in bl_fb_create().
	 */
	ret = drm_simple_display_pipe_init(dev, &kms->pipe, pipe,
					   formats, ARRAY_SIZE(formats),
					   NULL, &kms->connector);
	if (ret)
		goto cleanup;
	drm_mode_config_reset(dev);
	if (!kms->pipe.crtc.state || !kms->pipe.plane.state ||
	    !kms->connector.state) {
		ret = -ENOMEM;
		goto cleanup;
	}
#ifdef CONFIG_DRM_BL8000_NATIVE
	if (bl8000_native_requested()) {
		ret = bl_direct_init(dev);
		if (ret)
			goto cleanup;
	}
#endif
	ret = drm_dev_register(dev, 0);
	if (!ret) {
#ifdef CONFIG_DRM_BL8000_NATIVE
		if (bl8000_native_requested())
			bl_direct_registered(dev);
#endif
		bl_device = dev;
		return 0;
	}
cleanup:
	drm_mode_config_cleanup(dev);
	drm_dev_put(dev);
free:
	kfree(kms);
	return ret;
}

int bl8000_kms_register(struct device *parent)
{
	int ret;

	mutex_lock(&bl_register_lock);
	ret = bl_device ? -EALREADY : bl_register(parent);
	mutex_unlock(&bl_register_lock);
	return ret;
}

#ifdef CONFIG_BL8000_SYSTEM_SLEEP
/*
 * mtk_drm_sys_suspend/resume in the Image, +70ee0c and +70ee7c.
 * This bridge has a fixed connector and no polling work. The atomic
 * helpers retain the GEM references and complete pending commits. No
 * locks used by the plane callbacks may be held around either helper.
 */
int bl8000_kms_suspend(bool *active)
{
	struct drm_device *dev = bl_device;
	struct drm_atomic_state *state;
	struct drm_crtc_state *cs;
	struct bl8000_kms *kms;

	*active = false;
	if (!dev)
		return 0;
	if (!mutex_trylock(&bl_access))
		return -EBUSY;
	if (bl_unconfirmed || bl_pm_active) {
		mutex_unlock(&bl_access);
		return -EBUSY;
	}
#ifdef CONFIG_DRM_BL8000_NATIVE
	if (bl8000_native_requested()) {
		/* Suspend is permitted only after returning the confirmed
		 * console slot. Never suspend a DMA writer or re-arm on wake. */
		if (bl_files || bl_direct_busy() || bl_direct_allocated()) {
			mutex_unlock(&bl_access);
			return -EBUSY;
		}
		bl_pm_active = true;
		bl_direct_rate_changed();
		mutex_unlock(&bl_access);
		return 0;
	}
#endif
	bl_pm_active = true;
	mutex_unlock(&bl_access);

	kms = dev->dev_private;
	state = drm_atomic_helper_suspend(dev);
	if (IS_ERR(state)) {
		mutex_lock(&bl_access);
		bl_pm_active = false;
		mutex_unlock(&bl_access);
		return PTR_ERR(state);
	}
	cs = drm_atomic_get_new_crtc_state(state, &kms->pipe.crtc);
	*active = cs && cs->active;
	bl_pm_state = state;
	return 0;
}

int bl8000_kms_resume(bool retained)
{
	struct drm_device *dev = bl_device;
	struct drm_atomic_state *state = bl_pm_state;
	struct bl8000_kms *kms;
	bool have_front;
	int ret;

	if (!dev)
		return 0;
#ifdef CONFIG_DRM_BL8000_NATIVE
	if (bl8000_native_requested()) {
		mutex_lock(&bl_access);
		ret = !bl_pm_active ? -EINVAL : retained ? 0 : -ENOLINK;
		if (ret)
			WRITE_ONCE(bl_unconfirmed, true);
		bl_pm_active = false;
		mutex_unlock(&bl_access);
		return ret;
	}
#endif
	if (!state)
		return -EINVAL;
	bl_pm_state = NULL;
	kms = dev->dev_private;
	if (retained) {
		/* drm_atomic_helper_resume consumes state on success and error. */
		ret = drm_atomic_helper_resume(dev, state);
		if (!ret) {
			/* bl_update() has no return value. A failed CPU copy
			 * must not silently count as a restored active CRTC.
			 */
			mutex_lock(&kms->lock);
			have_front = !!kms->front;
			mutex_unlock(&kms->lock);
			if (!kms->pipe.crtc.state ||
			    !!kms->pipe.crtc.state->active != have_front)
				ret = -EIO;
		}
	} else {
		drm_atomic_state_put(state);
		ret = -ENOLINK;
	}
	if (ret)
		bl_restore(kms);
	mutex_lock(&bl_access);
	if (ret)
		WRITE_ONCE(bl_unconfirmed, true);
	bl_pm_active = false;
	mutex_unlock(&bl_access);
	return ret;
}
#endif
