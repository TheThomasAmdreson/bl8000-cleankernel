/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * BL8000, active single-link DSI0 video only. Included by bl8000-dsi.c
 * to keep the MMIO mappings and the handoff checks under one owner.
 * Image +765624 video INTEN, +766160 W0C, +76647c frame done,
 * +7664e8..+766510 VIDEO condition and +73ace4 DRM vblank.
 */
#define BL_DSI_SPI		313U
#define BL_DSI_INTEN		0x008
#define BL_DSI_FRAME		BIT(4)
#define BL_DSI_VIDEO_IRQS	(BL_DSI_FRAME | DSI_STREAM_ERROR)
#define BL_DSI_QUALIFY		3U
#define BL_DSI_PRIME_MS		150U
#define BL_DSI_WAIT_MAX_MS	250U

enum bl_irq_phase {
	BL_IRQ_OFF, BL_IRQ_CLAIM, BL_IRQ_PRIME, BL_IRQ_ACTIVE,
	BL_IRQ_DRAIN, BL_IRQ_FAILED,
};

struct bl_irq_stats {
	u64 seq, events, callbacks;
	u32 starts, stops, primed, late, early, stale;
	u32 conflicts, timeouts, stream_errors, cadence_us, pwm_only;
};

struct bl_dsi_frames {
	enum bl_irq_phase phase;
	void (*frame)(void *arg, u64 seq);
	void *arg;
	int irq, error, cleanup;
	bool owned, masked, changed;
	bool sampled, vm_start;
	u32 observed_mask;
	u32 saved, hz, vfp, streak;
	u64 period_ns, last_ns, floor;
	struct bl_irq_stats counts;
};

static DEFINE_RAW_SPINLOCK(bl_irq_lock);
static DECLARE_WAIT_QUEUE_HEAD(bl_irq_waitq);
static struct bl_dsi_frames bl_irq;

/* link_lock serializes DSI commands, timing transactions, PM and
 * start/stop. A failed mask restoration prohibits another transfer. */
static bool bl_irq_owns_link(void)
{
	lockdep_assert_held(&link_lock);
	return bl_irq.owned || bl_irq.cleanup;
}

static void bl_irq_conflict(bool blank)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&bl_irq_lock, flags);
	if (blank)
		bl_irq.counts.pwm_only++;
	else
		bl_irq.counts.conflicts++;
	raw_spin_unlock_irqrestore(&bl_irq_lock, flags);
}

/* Reject an alternate DT route, a shared action or an inherited wake
 * owner. Never set a wake bit. The DT mapping belongs to the platform,
 * not to the lifetime of a single DRM master. */
static int bl_dsi_line(void)
{
	struct of_phandle_args spec;
	struct irq_domain *domain;
	struct device_node *np;
	struct irq_data *data;
	struct resource regs;
	int irq = -ENODEV;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return -ENODEV;
	np = of_find_compatible_node(NULL, NULL, "mediatek,mt6877-dsi");
	if (!np || !of_device_is_available(np) ||
	    !of_device_is_compatible(np, "mediatek,dsi0") ||
	    of_address_to_resource(np, 0, &regs) || regs.start != BL_DSI_BASE ||
	    resource_size(&regs) != SZ_4K ||
	    of_find_property(np, "interrupts-extended", NULL) ||
	    of_property_count_u32_elems(np, "interrupts") != 3 ||
	    of_irq_parse_one(np, 0, &spec))
		goto put;
	if (!of_device_is_compatible(spec.np, "arm,gic-v3") ||
	    spec.args_count != 3 || spec.args[0] || spec.args[1] != BL_DSI_SPI ||
	    spec.args[2] != IRQ_TYPE_LEVEL_HIGH)
		goto parent;
	domain = irq_find_host(spec.np);
	if (!domain) {
		irq = -EPROBE_DEFER;
		goto parent;
	}
	irq = irq_find_mapping(domain, BL_DSI_SPI + 32);
	if (!irq)
		irq = irq_create_of_mapping(&spec);
	if (irq <= 0) {
		irq = -ENXIO;
		goto parent;
	}
	data = irq_get_irq_data(irq);
	if (!data || data->domain != domain || data->hwirq != BL_DSI_SPI + 32 ||
	    irqd_get_trigger_type(data) != IRQ_TYPE_LEVEL_HIGH ||
	    irqd_is_per_cpu(data))
		irq = -ENODEV;
	else if (irqd_is_wakeup_set(data) || !irqd_irq_disabled(data) ||
		 !can_request_irq(irq, 0))
		irq = -EBUSY;
parent:
	of_node_put(spec.np);
put:
	of_node_put(np);
	return irq;
}

static int bl_irq_preflight(struct bl8000_link *l, u32 *saved)
{
	struct bl8000_timing t;
	u32 start, mask;
	unsigned long flags;
	int ret;

	lockdep_assert_held(&link_lock);
	raw_spin_lock_irqsave(&bl_irq_lock, flags);
	bl_irq.sampled = false;
	raw_spin_unlock_irqrestore(&bl_irq_lock, flags);
	if (!l->mode || rate.blocked || !rate_pair(l->mode, l->mode) ||
	    (l->mode->hz != 60 && l->mode->hz != 90 && l->mode->hz != 120) ||
	    bl8000_panel_get_mode(l->panel, l->mode->hz) != l->mode)
		return -ENOLINK;
	ret = rate_read(l, &t);
	if (!ret)
		ret = check_rails(l);
	if (ret)
		return ret;
	if (!rate_signature(l, &t) || t.vfp != l->mode->vfp)
		return -ESTALE;
	if (rate_fault(&t))
		return -EIO;
	start = readl(l->dsi + DSI_START);
	mask = readl(l->dsi + BL_DSI_INTEN);
	if (start == U32_MAX || mask == U32_MAX)
		return -EIO;
	raw_spin_lock_irqsave(&bl_irq_lock, flags);
	bl_irq.observed_mask = mask;
	bl_irq.vm_start = !!(start & DSI_VM_START);
	bl_irq.sampled = true;
	raw_spin_unlock_irqrestore(&bl_irq_lock, flags);
	/* No handling or masking of unrelated command/ULPS/TE sources. */
	if ((start & DSI_VM_START) || (mask & ~BL_DSI_VIDEO_IRQS))
		return -EBUSY;
	*saved = mask;
	return 0;
}

/* No wake or trigger changes. Also covers a pending interrupt delivered
 * synchronously during registration, before any INTSTA write. */
static void bl_irq_mask_locked(struct bl_dsi_frames *f)
{
	if (!f->masked) {
		f->masked = true;
		disable_irq_nosync(f->irq);
	}
}

/* INTSTA is W0C. Do not consume VM completion, TE, error, or other bits. */
static int bl_irq_ack(void __iomem *dsi)
{
	u32 after;

	writel((u32)~BL_DSI_FRAME, dsi + DSI_INTSTA);
	after = readl(dsi + DSI_INTSTA);
	if (after == U32_MAX || (after & (DSI_STREAM_ERROR | BL_DSI_FRAME)))
		return -EIO;
	return 0;
}

/* Qualification requires two successive intervals around the panel
 * period. One coalesced interrupt counts as one frame only. A fast
 * retrigger cannot be used to retire a buffer. */
static int bl_irq_cadence(struct bl_dsi_frames *f, u64 now)
{
	u64 elapsed, period = f->period_ns;

	if (!now || now <= f->last_ns)
		return -EIO;
	if (!f->last_ns) {
		f->last_ns = now;
		f->counts.primed = 1;
		return 0;
	}
	elapsed = now - f->last_ns;
	if (elapsed < period / 2) {
		f->counts.early++;
		if (f->phase == BL_IRQ_PRIME)
			f->counts.primed = 0;
		return ++f->streak >= 3 ? -ERANGE : -EAGAIN;
	}
	f->streak = 0;
	f->last_ns = now;
	f->counts.cadence_us = min_t(u64, elapsed / NSEC_PER_USEC, U32_MAX);
	if (elapsed > period + period / 2)
		f->counts.late++;
	if (f->phase == BL_IRQ_PRIME) {
		if (elapsed < period * 3 / 4 || elapsed > period * 5 / 4)
			f->counts.primed = 1;
		else if (f->counts.primed < BL_DSI_QUALIFY)
			f->counts.primed++;
	}
	return 0;
}

/* The boot display keeps permanent MM gate references. The native owner
 * must stop before dropping its scanout/power lease. No sleepable clock,
 * regmap or panel operation belongs on this CPU IRQ path. */
static irqreturn_t bl_dsi_frame_irq(int irq, void *arg)
{
	struct bl_dsi_frames *f = arg;
	void (*frame)(void *, u64);
	unsigned long flags;
	void *cookie;
	u32 pending, rdma;
	u64 seq, now;
	int ret;

	raw_spin_lock_irqsave(&bl_irq_lock, flags);
	if (irq != f->irq || f->phase == BL_IRQ_OFF) {
		raw_spin_unlock_irqrestore(&bl_irq_lock, flags);
		return IRQ_NONE;
	}
	if (f->phase != BL_IRQ_PRIME && f->phase != BL_IRQ_ACTIVE) {
		f->counts.stale++;
		bl_irq_mask_locked(f);
		goto unlock;
	}
	ret = bl8000_display_ready();
	if (ret)
		goto fault;
	now = ktime_get_ns();
	pending = readl(lcd.dsi + DSI_INTSTA);
	rdma = readl(lcd.rdma + RDMA_INTSTA);
	ret = -EIO;
	if (pending == U32_MAX || rdma == U32_MAX ||
	    (pending & DSI_STREAM_ERROR) || (rdma & RDMA_ERRORS)) {
		f->counts.stream_errors++;
		goto fault;
	}
	ret = -ESTALE;
	if (readl(lcd.dsi + BL_DSI_INTEN) != (f->saved | BL_DSI_FRAME) ||
	    (readl(lcd.dsi + DSI_MODE) & 3) != 2 ||
	    readl(lcd.dsi + DSI_VFP) != f->vfp ||
	    (readl(lcd.rdma + RDMA_GLOBAL_CON) & 0x13) != 1) {
		f->counts.conflicts++;
		goto fault;
	}
	if (!(pending & BL_DSI_FRAME)) {
		/* A stale GIC delivery is possible around registration. */
		f->counts.stale++;
		if (++f->streak >= 3) {
			ret = -EPROTO;
			goto fault;
		}
		goto unlock;
	}
	ret = bl_irq_ack(lcd.dsi);
	if (ret) {
		f->counts.stream_errors++;
		goto fault;
	}
	f->counts.events++;
	ret = bl_irq_cadence(f, now);
	if (ret == -EAGAIN)
		goto unlock;
	if (ret)
		goto fault;
	frame = f->phase == BL_IRQ_ACTIVE ? f->frame : NULL;
	cookie = f->arg;
	seq = f->counts.seq + 1;
	/* One exclusive SPI. The handler cannot re-enter on this line.
	 * No DRM callback under our spin lock; stop synchronizes this IRQ
	 * before releasing the client, even on a failed INTEN restore. */
	if (frame) {
		raw_spin_unlock_irqrestore(&bl_irq_lock, flags);
		frame(cookie, seq);
		raw_spin_lock_irqsave(&bl_irq_lock, flags);
		f->counts.callbacks++;
	}
	f->counts.seq = seq;
	goto notify;

fault:
	f->error = ret;
	f->phase = BL_IRQ_FAILED;
	bl_irq_mask_locked(f);
notify:
	raw_spin_unlock_irqrestore(&bl_irq_lock, flags);
	wake_up_all(&bl_irq_waitq);
	return IRQ_HANDLED;
unlock:
	raw_spin_unlock_irqrestore(&bl_irq_lock, flags);
	return IRQ_HANDLED;
}

/* Zero frames denotes the internal priming wait, never a client wait. */
static int bl_irq_progress_locked(struct bl_dsi_frames *f, u64 after,
				  unsigned int frames)
{
	if (f->phase == BL_IRQ_FAILED)
		return f->error;
	if (!frames)
		return f->phase == BL_IRQ_PRIME ?
			f->counts.primed >= BL_DSI_QUALIFY : -ESHUTDOWN;
	if (f->phase != BL_IRQ_ACTIVE)
		return -ESHUTDOWN;
	if (after < f->floor || after > f->counts.seq)
		return -ESTALE;
	return f->counts.seq - after >= frames;
}

static bool bl_irq_done(u64 after, unsigned int frames)
{
	unsigned long flags;
	int ret;

	raw_spin_lock_irqsave(&bl_irq_lock, flags);
	ret = bl_irq_progress_locked(&bl_irq, after, frames);
	raw_spin_unlock_irqrestore(&bl_irq_lock, flags);
	return ret != 0;
}

static int bl_irq_wait(u64 after, unsigned int frames, unsigned int timeout)
{
	struct bl_dsi_frames *f = &bl_irq;
	unsigned long flags;
	long left;
	int ret;

	left = wait_event_timeout(bl_irq_waitq, bl_irq_done(after, frames),
				  msecs_to_jiffies(timeout));
	raw_spin_lock_irqsave(&bl_irq_lock, flags);
	ret = bl_irq_progress_locked(f, after, frames);
	if (ret >= 0 && (!left || !ret)) {
		f->counts.timeouts++;
		ret = -ETIMEDOUT;
	} else if (ret > 0) {
		if (!frames) {
			f->counts.starts++;
			f->floor = f->counts.seq;
			f->phase = BL_IRQ_ACTIVE;
		}
		ret = 0;
	}
	raw_spin_unlock_irqrestore(&bl_irq_lock, flags);
	return ret;
}

int bl8000_dsi_irq_seq(u64 *seq)
{
	unsigned long flags;
	int ret;

	if (!seq)
		return -EINVAL;
	raw_spin_lock_irqsave(&bl_irq_lock, flags);
	ret = bl_irq.phase == BL_IRQ_FAILED ? bl_irq.error : -ESHUTDOWN;
	if (bl_irq.phase == BL_IRQ_ACTIVE) {
		*seq = bl_irq.counts.seq;
		ret = 0;
	}
	raw_spin_unlock_irqrestore(&bl_irq_lock, flags);
	return ret;
}

int bl8000_dsi_irq_wait(u64 after, unsigned int frames, unsigned int timeout_ms)
{
	if (!frames || frames > 4 || !timeout_ms ||
	    timeout_ms > BL_DSI_WAIT_MAX_MS)
		return -EINVAL;
	return bl_irq_wait(after, frames, timeout_ms);
}

static int bl_irq_restore(struct bl_dsi_frames *f)
{
	void __iomem *enable = lcd.dsi + BL_DSI_INTEN;
	u32 actual;
	int ret;

	if (!f->changed)
		return 0;
	ret = bl8000_display_clocked();
	if (ret)
		return ret;
	actual = readl(enable);
	if (actual == U32_MAX)
		return -EIO;
	if (actual == f->saved)
		return 0;
	/* Do not overwrite an unowned change. The Linux line remains
	 * disabled on this exit and further DSI transactions are barred. */
	if (actual != (f->saved | BL_DSI_FRAME))
		return -ESTALE;
	writel(f->saved, enable);
	return readl(enable) == f->saved ? 0 : -EIO;
}

static int bl_irq_release(int error)
{
	struct bl_dsi_frames *f = &bl_irq;
	unsigned long flags;
	int ret;

	lockdep_assert_held(&link_lock);
	if (!f->owned)
		return f->cleanup;
	raw_spin_lock_irqsave(&bl_irq_lock, flags);
	if (!f->error)
		f->error = error;
	f->phase = BL_IRQ_DRAIN;
	bl_irq_mask_locked(f);
	raw_spin_unlock_irqrestore(&bl_irq_lock, flags);
	wake_up_all(&bl_irq_waitq);
	synchronize_irq(f->irq);
	ret = bl_irq_restore(f);
	/* free_irq shuts down this sole action even when INTEN was
	 * already enabled at handoff, or the block is no longer clocked. */
	free_irq(f->irq, f);
	raw_spin_lock_irqsave(&bl_irq_lock, flags);
	f->counts.stops++;
	f->cleanup = ret;
	f->owned = false;
	f->changed = false;
	f->frame = NULL;
	f->arg = NULL;
	f->irq = 0;
	f->phase = BL_IRQ_OFF;
	raw_spin_unlock_irqrestore(&bl_irq_lock, flags);
	return ret;
}

int bl8000_dsi_irq_stop(void)
{
	bool owned;
	int ret;

	mutex_lock(&link_lock);
	owned = bl_irq.owned;
	ret = bl_irq_release(0);
	/* Detect a failure after the last observed frame but before
	 * entering DRAIN. The handler is synchronized here. A clean
	 * INTEN restore alone does not validate that observation. */
	if (!ret && owned)
		ret = bl_irq.error;
	mutex_unlock(&link_lock);
	return ret;
}

static int bl_irq_arm(struct bl_dsi_frames *f)
{
	void __iomem *dsi = lcd.dsi;
	u32 saved, pending, mask;
	unsigned long flags;
	int ret;

	/* The registration IRQ can run before request_irq() returns.
	 * Drain that path before clearing the inherited frame status. */
	raw_spin_lock_irqsave(&bl_irq_lock, flags);
	f->owned = true;
	bl_irq_mask_locked(f);
	raw_spin_unlock_irqrestore(&bl_irq_lock, flags);
	synchronize_irq(f->irq);

	ret = bl_irq_preflight(&lcd, &saved);
	if (ret)
		return ret;
	if (saved != f->saved)
		return -ESTALE;
	pending = readl(dsi + DSI_INTSTA);
	if (pending == U32_MAX || (pending & DSI_STREAM_ERROR))
		return -EIO;
	ret = bl_irq_ack(dsi);
	if (ret)
		return ret;
	mask = saved | BL_DSI_FRAME;
	f->changed = true;
	if (mask != saved)
		writel(mask, dsi + BL_DSI_INTEN);
	if (readl(dsi + BL_DSI_INTEN) != mask)
		return -EIO;

	raw_spin_lock_irqsave(&bl_irq_lock, flags);
	if (pending & BL_DSI_FRAME)
		f->counts.stale++;
	f->phase = BL_IRQ_PRIME;
	f->masked = false;
	raw_spin_unlock_irqrestore(&bl_irq_lock, flags);
	enable_irq(f->irq);
	return bl_irq_wait(0, 0, BL_DSI_PRIME_MS);
}

int bl8000_dsi_irq_start(void (*frame)(void *arg, u64 seq), void *arg)
{
	struct bl_dsi_frames *f = &bl_irq;
	unsigned long flags;
	u32 saved;
	int ret, irq, cleanup;

	if (!frame)
		return -EINVAL;
	/* Called with the scanout owner pinned. Never wait backwards on
	 * refresh_lock, which is outside scan_lock in the mode path. */
	if (!mutex_trylock(&refresh_lock)) {
		bl_irq_conflict(false);
		return -EBUSY;
	}
	mutex_lock(&link_lock);
	if (bl_irq_owns_link()) {
		ret = f->cleanup ?: -EBUSY;
		bl_irq_conflict(false);
		goto out;
	}

	ret = bl_irq_preflight(&lcd, &saved);
	if (ret)
		goto fail;
	irq = bl_dsi_line();
	if (irq < 0) {
		ret = irq;
		goto fail;
	}
	raw_spin_lock_irqsave(&bl_irq_lock, flags);
	f->phase = BL_IRQ_CLAIM;
	f->error = 0;
	f->masked = false;
	f->irq = irq;
	f->saved = saved;
	f->frame = frame;
	f->arg = arg;
	f->vfp = lcd.mode->vfp;
	f->hz = lcd.mode->hz;
	f->period_ns = DIV_ROUND_CLOSEST(NSEC_PER_SEC, f->hz);
	f->last_ns = 0;
	f->streak = 0;
	f->counts.primed = 0;
	f->counts.cadence_us = 0;
	raw_spin_unlock_irqrestore(&bl_irq_lock, flags);

	ret = request_irq(irq, bl_dsi_frame_irq, IRQF_NO_THREAD,
			  "bl8000-dsi0-frame", f);
	if (ret)
		goto fail;
	ret = bl_irq_arm(f);
	if (ret) {
		cleanup = bl_irq_release(ret);
		if (cleanup)
			ret = cleanup;
	}
	goto out;
fail:
	raw_spin_lock_irqsave(&bl_irq_lock, flags);
	if (ret == -EBUSY)
		f->counts.conflicts++;
	f->phase = BL_IRQ_OFF;
	f->frame = NULL;
	f->arg = NULL;
	f->irq = 0;
	f->error = ret;
	raw_spin_unlock_irqrestore(&bl_irq_lock, flags);
out:
	mutex_unlock(&link_lock);
	mutex_unlock(&refresh_lock);
	return ret;
}

/* Passive snapshot. No register reads, acknowledgements or API calls. */
static ssize_t dsi_irq_show(struct kobject *kobj, struct kobj_attribute *attr,
			    char *buf)
{
	struct bl_dsi_frames *f = &bl_irq;
	struct bl_irq_stats c;
	unsigned long flags;
	const char *state;
	u32 hz;
	int error, cleanup;
	bool owned, active, prior, sampled, vm;
	u32 mask;

	raw_spin_lock_irqsave(&bl_irq_lock, flags);
	c = f->counts;
	hz = f->hz;
	error = f->error;
	cleanup = f->cleanup;
	owned = f->owned;
	active = f->phase == BL_IRQ_ACTIVE;
	prior = !!(f->saved & BL_DSI_FRAME);
	sampled = f->sampled;
	mask = sampled ? f->observed_mask : 0;
	vm = sampled && f->vm_start;
	state = cleanup ? "blocked" : f->phase == BL_IRQ_DRAIN ? "stopping" :
		error ? "failed" : active ? "active" :
		f->phase == BL_IRQ_OFF ? "off" : "arming";
	raw_spin_unlock_irqrestore(&bl_irq_lock, flags);
	return scnprintf(buf, PAGE_SIZE,
			 "source=dsi0-frame state=%s owned=%u active=%u "
			 "error=%d cleanup=%d hz=%u seq=%llu events=%llu "
			 "callbacks=%llu starts=%u stops=%u primed=%u "
			 "late=%u early=%u stale=%u conflicts=%u timeouts=%u "
			 "stream_errors=%u cadence_us=%u prior_frame=%u pwm_only=%u "
			 "mask_valid=%u inten=%x outside=%x vm_start=%u\n",
			 state, owned, active, error, cleanup, hz,
			 (unsigned long long)c.seq, (unsigned long long)c.events,
			 (unsigned long long)c.callbacks, c.starts, c.stops,
			 c.primed, c.late, c.early, c.stale, c.conflicts,
			 c.timeouts, c.stream_errors, c.cadence_us, prior, c.pwm_only,
			 sampled, mask, mask & ~(u32)BL_DSI_VIDEO_IRQS, vm);
}

static struct kobj_attribute dsi_irq_attr = __ATTR_RO(dsi_irq);
