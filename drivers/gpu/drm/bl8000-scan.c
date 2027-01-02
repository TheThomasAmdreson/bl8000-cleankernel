// SPDX-License-Identifier: GPL-2.0-only
/* BL8000, single owner of the inherited video-mode DSI0 path. */
#include <linux/capability.h>
#include <linux/delay.h>
#include <linux/mutex.h>
#include <linux/sysfs.h>
#include <linux/soc/mediatek/bl8000-display.h>
#include <linux/soc/mediatek/bl8000-dsi-irq.h>
#include <linux/soc/mediatek/bl8000-gce.h>
#include <drm/drmP.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_vblank.h>
#include "bl8000-direct.h"

#define BL_SCAN_MS 120U
#define BL_SCAN_FRAMES 2U

/* kms->lock protects all fields except the IRQ callback gate and counter.
 * Frame references survive a lost latch acknowledgement. */
struct bl_scan {
	struct bl8000_kms *kms;
	struct bl8000_native_pool pool;
	struct drm_framebuffer *candidate;
	const char *stage, *failed_at;
	int error, cleanup;
	bool qualified, running, held, irq, counted, referenced, gate;
	unsigned int index;
	unsigned int probes, passes, shows, switches, restores, failed;
	unsigned int acknowledged, cancelled;
	atomic64_t interrupts;
	u64 receipt;
};

static struct bl_scan scan = {
	.stage = "idle",
	.failed_at = "none",
	.index = BL_NATIVE_NONE,
};

bool bl_direct_busy(void)
{
	return READ_ONCE(scan.running) || READ_ONCE(scan.held);
}

/* Called while the atomic locks are held. Reject known failures before
 * software state swap. The sleepable owner checks again in the tail. */
int bl_direct_admit(bool active)
{
	if (!active)
		return 0;
	if (READ_ONCE(scan.held))
		return -EIO;
	return READ_ONCE(scan.qualified) ? 0 : -EAGAIN;
}

void bl_direct_rate_changed(void)
{
	struct bl8000_kms *kms = smp_load_acquire(&scan.kms);

	if (kms) {
		mutex_lock(&kms->lock);
		WRITE_ONCE(scan.qualified, false);
		mutex_unlock(&kms->lock);
	}
}

int bl_direct_enable_irq(struct drm_simple_display_pipe *pipe)
{
	/* Called under the DRM vblank lock. The display owner controls
	 * clocks and the physical IRQ line in process context. */
	if (!READ_ONCE(scan.irq) || !scan.kms || pipe != &scan.kms->pipe)
		return -ENOLINK;
	WRITE_ONCE(scan.gate, true);
	return 0;
}

void bl_direct_disable_irq(struct drm_simple_display_pipe *pipe)
{
	if (scan.kms && pipe == &scan.kms->pipe)
		WRITE_ONCE(scan.gate, false);
}

void bl_direct_frame(void *cookie, u64 seq)
{
	struct drm_crtc *crtc = cookie;

	if (seq && READ_ONCE(scan.gate) && drm_crtc_handle_vblank(crtc))
		atomic64_inc(&scan.interrupts);
}

/* Sample AFTER the GCE completion. The DSI sequence is published after
 * the corresponding DRM callback returns. Require fresh events in all
 * three counters, then the full live route including the new address. */
static int bl_confirm(struct bl_scan *s, unsigned int target)
{
	struct drm_crtc *crtc = &s->kms->pipe.crtc;
	u64 first, last, irq, count, after;
	int ret;

	if (!bl8000_gce_idle())
		return -EBUSY;
	s->stage = "frame-start";
	irq = atomic64_read(&s->interrupts);
	count = drm_crtc_vblank_count(crtc);
	ret = bl8000_dsi_irq_seq(&first);
	if (ret)
		return ret;
	s->stage = "frame-done";
	ret = bl8000_dsi_irq_wait(first, BL_SCAN_FRAMES, BL_SCAN_MS);
	if (ret)
		return ret;
	s->stage = "readback";
	ret = bl8000_native_route(&s->pool, target);
	if (ret)
		return ret;
	ret = bl8000_dsi_irq_seq(&last);
	if (ret)
		return ret;
	after = drm_crtc_vblank_count(crtc);
	if (!s->referenced || !READ_ONCE(s->gate) || last < first ||
	    last - first < BL_SCAN_FRAMES || after < count ||
	    after - count < BL_SCAN_FRAMES ||
	    (u64)atomic64_read(&s->interrupts) - irq < BL_SCAN_FRAMES ||
	    !bl8000_gce_idle())
		return -EIO;
	s->receipt = after;
	s->index = target;
	return 0;
}

static int bl_irq_begin(struct bl_scan *s, bool count)
{
	struct drm_crtc *crtc = &s->kms->pipe.crtc;
	int ret;

	s->stage = "dsi-start";
	ret = bl8000_dsi_irq_start(bl_direct_frame, crtc);
	if (ret)
		return ret;
	WRITE_ONCE(s->irq, true);
	if (!count)
		return 0;
	s->stage = "vblank-on";
	drm_crtc_vblank_on(crtc);
	s->counted = true;
	ret = drm_crtc_vblank_get(crtc);
	if (ret)
		return ret;
	s->referenced = true;
	return 0;
}

static int bl_irq_end(struct bl_scan *s)
{
	struct drm_crtc *crtc = &s->kms->pipe.crtc;

	if (s->referenced) {
		drm_crtc_vblank_put(crtc);
		s->referenced = false;
	}
	if (s->counted) {
		drm_crtc_vblank_off(crtc);
		s->counted = false;
	}
	WRITE_ONCE(s->gate, false);
	WRITE_ONCE(s->irq, false);
	return bl8000_dsi_irq_stop();
}

static int bl_release_hw(struct bl_scan *s, bool uncertain)
{
	int gce = bl8000_gce_exit();
	int dsi = bl_irq_end(s);

	s->cleanup = gce ?: dsi;
	WRITE_ONCE(s->held, uncertain || !!gce || !!dsi);
	WRITE_ONCE(s->running, false);
	if (s->held)
		WRITE_ONCE(s->qualified, false);
	return s->cleanup;
}

static int bl_engine(struct bl_scan *s)
{
	int ret;

	s->stage = "gce-open";
	ret = bl8000_gce_init(s->pool.base, BL_NATIVE_FRAME);
	if (ret)
		return ret;
	s->stage = "gce-test";
	return bl8000_gce_test();
}

static bool same_pool(const struct bl8000_native_pool *a,
		      const struct bl8000_native_pool *b)
{
	return a->base == b->base && a->home == b->home && a->hz == b->hz;
}

static void bl_record(struct bl_scan *s, int ret, const char *stage)
{
	s->error = ret;
	if (ret) {
		s->failed++;
		s->failed_at = stage;
		WRITE_ONCE(s->qualified, false);
		s->stage = s->held ? "held" : "failed";
	}
}

/* A probe never programs OVL. Even a native boot uses the ordinary
 * console until the operator asks for a test and DRM commits a buffer. */
enum bl_probe { BL_ROUTE, BL_IRQ, BL_GCE };

static int bl_probe_locked(struct bl_scan *s, enum bl_probe probe)
{
	u64 start;
	int ret, close;

	lockdep_assert_held(&s->kms->lock);
	if (s->held || s->running || s->kms->front || s->candidate)
		return -EBUSY;
	WRITE_ONCE(s->qualified, false);
	s->probes++;
	s->stage = "lease";
	ret = bl8000_native_lock(&s->pool, false);
	if (ret)
		goto fail;
	s->index = s->pool.home;
	s->stage = "route";
	ret = bl8000_native_route(&s->pool, s->index);
	if (ret || probe == BL_ROUTE)
		goto release;
	ret = bl_irq_begin(s, false);
	if (!ret && probe == BL_GCE)
		ret = bl_engine(s);
	if (!ret) {
		s->stage = "probe-frame";
		ret = bl8000_dsi_irq_seq(&start);
		if (!ret)
			ret = bl8000_dsi_irq_wait(start, BL_SCAN_FRAMES, BL_SCAN_MS);
		if (!ret)
			ret = bl8000_native_route(&s->pool, s->index);
	}
	close = bl_release_hw(s, false);
	if (!ret && close) {
		s->stage = "probe-close";
		ret = close;
	}
release:
	bl8000_native_unlock(false, ret);
fail:
	bl_record(s, ret, s->stage);
	if (!ret) {
		s->failed_at = "none";
		s->stage = probe == BL_ROUTE ? "route-ok" :
			   probe == BL_IRQ ? "irq-ok" : "qualified";
		WRITE_ONCE(s->qualified, probe == BL_GCE);
		if (s->qualified)
			s->passes++;
	}
	return ret;
}

/* Allocate only on a live and previously qualified route. kms->lock
 * excludes any change of non-console slot while it is being scrubbed. */
int bl_direct_pool(struct bl8000_kms *kms, struct bl8000_native_pool *out)
{
	struct bl_scan *s = &scan;
	int ret;

	lockdep_assert_held(&kms->lock);
	if (s->kms != kms || s->held || !s->qualified)
		return -EAGAIN;
	ret = bl8000_native_lock(out, s->running);
	if (!ret) {
		ret = same_pool(&s->pool, out) ?
			bl8000_native_route(out, s->index) : -ESTALE;
		bl8000_native_unlock(s->running, ret);
	}
	if (ret)
		bl_record(s, ret, "allocation-route");
	return ret;
}

static int bl_select(struct bl_scan *s, unsigned int target)
{
	int ret;

	s->stage = "before-switch";
	ret = bl8000_native_route(&s->pool, s->index);
	if (ret)
		return ret;
	if (s->index != target) {
		s->stage = "gce-switch";
		ret = bl8000_gce_switch(s->index, target, s->pool.home);
		if (ret)
			return ret;
		s->switches++;
	}
	return bl_confirm(s, target);
}

/* A failed GCE wait is ambiguous. Do not repeat a flip. A single return
 * to home is possible only if the command thread is idle, the address
 * agrees with one of our pins, fresh DSI IRQs still arrive and every
 * other part of the live route matches. Never retry a failed home write. */
static int bl_recover(struct bl_scan *s, unsigned int target, bool returning)
{
	unsigned int old = s->index, home = s->pool.home;
	int ret;

	if (!s->referenced || !bl8000_gce_idle())
		return -EBUSY;
	if (!bl8000_native_route(&s->pool, home))
		return bl_confirm(s, home);
	if (returning)
		return -EIO;
	if (!bl8000_native_route(&s->pool, old))
		ret = bl_confirm(s, old);
	else if (target < BL_NATIVE_SLOTS && target != old &&
		 !bl8000_native_route(&s->pool, target))
		ret = bl_confirm(s, target);
	else
		return -ESTALE;
	if (ret)
		return ret;
	ret = bl8000_gce_exit();
	if (!ret)
		ret = bl_engine(s);
	if (!ret)
		ret = bl_select(s, home);
	return ret;
}

static void bl_forget_frames(struct bl_scan *s)
{
	bl_direct_drop(s->kms->front);
	s->kms->front = NULL;
	bl_direct_drop(s->candidate);
	s->candidate = NULL;
}

/* Called once for the fixed CRTC in the atomic tail. Disable is also
 * used by lastclose. A cancelled update never manufactures a vblank. */
int bl8000_drm_scanout_commit(struct bl8000_kms *kms, struct drm_framebuffer *next)
{
	struct bl_scan *s = &scan;
	struct bl8000_native_pool pool;
	struct bl_direct_bo *bo;
	const char *phase;
	unsigned int to;
	bool recover, owned;
	int ret, undo = 0, close;

	lockdep_assert_held(&kms->lock);
	if (s->kms != kms || s->held)
		return -EIO;
	if (!next && !s->running)
		return s->error;
	if (next && !s->qualified)
		return -EAGAIN;
	owned = s->running;
	to = s->pool.home;
	recover = owned;
	s->stage = "acquire";
	ret = bl8000_native_lock(&pool, owned);
	if (ret) {
		if (owned)
			bl_release_hw(s, true);
		bl_record(s, ret, "acquire");
		return ret;
	}
	if (!same_pool(&pool, &s->pool)) {
		ret = -ESTALE;
		goto fail;
	}
	if (next) {
		s->stage = "buffer";
		bo = bl_direct_buffer(next);
		if (!bo || bo->slot == pool.home ||
		    bo->phys != pool.base + bo->slot * BL_NATIVE_FRAME) {
			ret = -ESTALE;
			goto fail;
		}
		to = bo->slot;
		ret = bl_direct_flush(next, true);
		if (ret)
			goto fail;
		s->candidate = next;
	}
	if (!owned) {
		s->stage = "initial-route";
		ret = bl8000_native_route(&pool, pool.home);
		if (ret)
			goto fail;
		ret = bl_irq_begin(s, true);
		if (!ret)
			ret = bl_engine(s);
		if (ret)
			goto fail;
	}
	recover = true;
	ret = bl_select(s, to);
	if (ret)
		goto fail;
	if (next) {
		bl_direct_drop(kms->front);
		kms->front = s->candidate;
		s->candidate = NULL;
		WRITE_ONCE(s->running, true);
		s->shows++;
		s->stage = "active";
	} else {
		s->restores++;
		s->stage = "return";
		ret = bl_release_hw(s, false);
		if (!ret) {
			bl_forget_frames(s);
			s->stage = "console";
		}
	}
	bl_record(s, ret, s->stage);
	bl8000_native_unlock(s->running || s->held, ret);
	return ret;

fail:
	phase = s->stage;
	if (recover)
		undo = same_pool(&pool, &s->pool) ? bl_recover(s, to, !next) : -ESTALE;
	close = bl_release_hw(s, undo != 0);
	if (undo && !close)
		s->cleanup = undo;
	if (!s->held) {
		bl_forget_frames(s);
		if (recover)
			s->restores++;
	}
	bl_record(s, ret, phase);
	bl8000_native_unlock(s->held, ret);
	return ret;
}

void bl_direct_receipt(struct bl8000_kms *kms, bool delivered)
{
	lockdep_assert_held(&kms->lock);
	if (delivered)
		scan.acknowledged++;
	else
		scan.cancelled++;
}

void bl_direct_registered(struct drm_device *dev)
{
	smp_store_release(&scan.kms, dev->dev_private);
}

/* bl_access excludes new opens between checking the live console and
 * starting DCS. PM closes the same gate before it freezes fbcon. Hold
 * subsequent opens until the panel wake has completed or a new boot. */
static bool native_panel_dark;

bool bl8000_native_panel_dark(void)
{
	return smp_load_acquire(&native_panel_dark);
}

void bl8000_native_panel_inhibit(bool inhibit)
{
	smp_store_release(&native_panel_dark, inhibit);
}

int bl8000_native_panel_ready(void)
{
	struct bl8000_kms *kms = smp_load_acquire(&scan.kms);
	int ret = 0;

	if (!kms || !bl8000_native_requested())
		return -ENODEV;
	mutex_lock(&kms->lock);
	if (bl_direct_busy() || bl_direct_allocated() || kms->front ||
	    scan.candidate || scan.irq || scan.referenced || !bl8000_gce_idle())
		ret = -EBUSY;
	else if (!scan.qualified || !scan.passes || scan.failed || scan.error ||
		 scan.cleanup || scan.cancelled || scan.acknowledged < 4 ||
		 !scan.restores || !scan.receipt || scan.index != scan.pool.home)
		ret = -EAGAIN;
	mutex_unlock(&kms->lock);
	return ret;
}

static ssize_t native_show(struct kobject *kobj, struct kobj_attribute *attr,
			   char *buf)
{
	struct bl_scan *s = &scan;
	struct bl8000_kms *kms = smp_load_acquire(&s->kms);
	struct bl_direct_counts *c = &bl_direct_counts;
	int n;

	if (!bl8000_native_requested())
		return scnprintf(buf, PAGE_SIZE, "profile=lk irq=0\n");
	if (!kms)
		return scnprintf(buf, PAGE_SIZE, "profile=native stage=unregistered error=%d\n",
				 -ENODEV);
	mutex_lock(&kms->lock);
	n = scnprintf(buf, PAGE_SIZE,
		      "profile=native stage=%s failed_at=%s error=%d cleanup=%d qualified=%u "
		      "owner=%s home=%d active=%d hz=%u irq=%u probes=%u passes=%u "
		      "shows=%u switches=%u restores=%u failures=%u delivered=%u cancelled=%u "
		      "vblanks=%llu receipt=%llu buffers=%u created=%d freed=%d flushes=%d "
		      "exports=%d attaches=%d detaches=%d maps=%d unmaps=%d fences=%d cpu_reads=%d\n",
		      s->stage, s->failed_at, s->error, s->cleanup, s->qualified,
		      s->held ? "held" : s->running ? "drm" : "console",
		      s->pool.base ? (int)s->pool.home : -1,
		      s->held || s->index >= BL_NATIVE_SLOTS ? -1 : (int)s->index,
		      s->pool.hz, s->irq, s->probes, s->passes, s->shows, s->switches,
		      s->restores, s->failed, s->acknowledged, s->cancelled,
		      (unsigned long long)atomic64_read(&s->interrupts),
		      (unsigned long long)s->receipt, bl_direct_allocated(),
		      atomic_read(&c->created), atomic_read(&c->freed), atomic_read(&c->flushed),
		      atomic_read(&c->exports), atomic_read(&c->attaches),
		      atomic_read(&c->detaches), atomic_read(&c->gpu_maps),
		      atomic_read(&c->gpu_unmaps), atomic_read(&c->gpu_fences),
		      atomic_read(&c->cpu_reads));
	mutex_unlock(&kms->lock);
	return n;
}

static ssize_t native_store(struct kobject *kobj, struct kobj_attribute *attr,
			    const char *buf, size_t count)
{
	struct bl8000_kms *kms = smp_load_acquire(&scan.kms);
	enum bl_probe which;
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (!kms || !bl8000_native_requested())
		return -ENODEV;
	if (sysfs_streq(buf, "path"))
		which = BL_ROUTE;
	else if (sysfs_streq(buf, "irq"))
		which = BL_IRQ;
	else if (sysfs_streq(buf, "probe"))
		which = BL_GCE;
	else
		return -EINVAL;

	/* Holds bl_access. Excludes opens, refresh and display suspend. */
	ret = bl8000_kms_rate_begin();
	if (ret)
		return ret;
	mutex_lock(&kms->lock);
	if (bl8000_native_panel_dark())
		ret = -EHOSTDOWN;
	else
		ret = bl_direct_allocated() ? -EBUSY : bl_probe_locked(&scan, which);
	mutex_unlock(&kms->lock);
	bl8000_kms_rate_end(false, false);
	return ret ? ret : count;
}

static ssize_t native_route_show(struct kobject *kobj, struct kobj_attribute *attr,
				 char *buf)
{
	return bl8000_native_route_format(buf, PAGE_SIZE);
}

static ssize_t gce_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return bl8000_gce_format(buf, PAGE_SIZE);
}

/* Independent lifetime counters. Identifiers and addresses stay private. */
static ssize_t gbm_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct bl_direct_counts *c = &bl_direct_counts;

	return scnprintf(buf, PAGE_SIZE,
			 "abi=1 armed=%d jobs=%d raster=%d sealed=%d accepted=%d faults=%d\n",
			 atomic_read(&c->armed), atomic_read(&c->jobs), atomic_read(&c->raster),
			 atomic_read(&c->sealed), atomic_read(&c->accepted), atomic_read(&c->faults));
}
static struct kobj_attribute gbm_attr = __ATTR_RO(gbm);
static struct kobj_attribute native_attr = __ATTR(native, 0600, native_show, native_store);
static struct kobj_attribute route_attr = __ATTR_RO(native_route);
static struct kobj_attribute gce_attr = __ATTR_RO(gce);

void bl_direct_files(struct kobject *dir)
{
	if (sysfs_create_file(dir, &route_attr.attr) ||
	    sysfs_create_file(dir, &gce_attr.attr) ||
	    sysfs_create_file(dir, &native_attr.attr) ||
	    sysfs_create_file(dir, &gbm_attr.attr))
		pr_warn("BL8000: native display controls unavailable\n");
}
