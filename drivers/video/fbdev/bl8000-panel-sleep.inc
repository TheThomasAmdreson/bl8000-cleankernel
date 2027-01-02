/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Retained-power panel sleep, native BL8000 display only. Included from
 * bl8000-dsi.c. The VM transport belongs to the live DSI link. There is
 * deliberately no address, data or power-rail operation in its ABI.
 */
#define BL_VM_DATA0		0x134
#define BL_VM_IDLE		(DSI_VM_EN | DSI_VM_VFP)
#define BL_VM_PAGE0		0x000778ffU
#define BL_VM_TIMEOUT_US	100000U

struct bl_panel_session {
	const char *stage, *source, *check;
	unsigned int hz, cmd, submitted, done, sleeps, wakes;
	unsigned int pm_sleeps, pm_wakes, pwm_only;
	unsigned int rdma_acks;
	u32 rdma_seen;
	int error, cleanup;
	bool armed, asleep, blocked, payload_verified;
};

struct bl_panel_sequence {
	bool wake;
	unsigned int index;
};

/* DVFSRC can expose a transient target/OPP tuple while its read-side
 * snapshot is changing. This is a read-only preflight: retry only EAGAIN,
 * with a short bounded gap. Persistent admission failures still stop before
 * any panel packet; never retry a DSI transfer here.
 */
static int bl_panel_bandwidth_check(struct bl8000_link *l)
{
	unsigned int attempt;
	int ret = -EAGAIN;

	for (attempt = 0; attempt < 3; attempt++) {
		ret = bl8000_rate_bandwidth(l->mode);
		if (ret != -EAGAIN || attempt == 2)
			break;
		usleep_range(2000, 2500);
	}
	return ret;
}

/* Diagnostic reads do not sample hardware, even during suspend. */
static struct bl_panel_session panel_pm = {
	.stage = "idle",
	.source = "none",
	.check = "idle",
};

/* MTK RDMA_INTSTA is W0C (the stock IRQ handler writes ~status). A
 * bootloader-owned stream can leave an old underflow latched indefinitely
 * when Linux has no RDMA IRQ owner. Retire only bit 4, then require four
 * moving frame crossings and a clean second status sample. A recurring
 * underflow remains a hard refusal before any DSI packet.
 */
static int bl_panel_recheck_underflow(struct bl8000_link *l,
				      struct bl8000_timing *t)
{
	struct bl_panel_session *p = &panel_pm;
	struct bl8000_refresh sample = { };
	u32 status, row;
	int ret;

	p->rdma_seen |= t->rdma_int & RDMA_ERRORS;
	if (t->dsi_int & DSI_STREAM_ERROR || (t->rdma_int & BIT(3)))
		return -EIO;
	if (!(t->rdma_int & BIT(4)))
		return 0;
	p->rdma_seen |= BIT(4);
	p->check = "rdma-ack";
	writel(~(u32)BIT(4), l->rdma + RDMA_INTSTA);
	status = readl(l->rdma + RDMA_INTSTA);
	if (status == U32_MAX || (status & RDMA_ERRORS))
		return -EIO;
	p->rdma_acks++;
	p->check = "rdma-confirm";
	ret = observe_rate(l, l->mode, &row, &sample);
	if (ret)
		return ret;
	ret = rate_read(l, t);
	if (ret)
		return ret;
	if (!rate_signature(l, t) || t->vfp != l->mode->vfp ||
	    rate_fault(t))
		return -EIO;
	return check_rails(l);
}

static bool bl_panel_manual(void)
{
	return READ_ONCE(panel_pm.armed);
}

static int bl_panel_guard(struct bl8000_link *l)
{
	struct bl_panel_session *p = &panel_pm;
	struct bl8000_timing t;
	u32 start, mask;
	int ret;

	lockdep_assert_held(&link_lock);
	p->check = "native";
	if (!bl8000_native_requested() || !l->mode || rate.blocked)
		return -ENOLINK;
	p->check = "owners";
	if (bl_irq_owns_link() || !bl8000_gce_idle())
		return -EBUSY;
	p->check = "mode";
	if (!rate_pair(l->mode, l->mode) ||
	    bl8000_panel_get_mode(l->panel, l->mode->hz) != l->mode)
		return -ESTALE;
	p->check = "planes";
	ret = bl8000_rate_planes_check();
	if (!ret) {
		p->check = "timing";
		ret = rate_read(l, &t);
	}
	if (!ret) {
		p->check = "rails";
		ret = check_rails(l);
	}
	if (ret)
		return ret;
	/* Image +760f10..+760f40 selects VM from MODE, not CON[1].
	 * Admit the missing EN bit only on the exact live LK signature
	 * of video_signature(). Never write CON or switch video modes.
	 */
	p->check = "signature";
	if (!rate_signature(l, &t) || t.vfp != l->mode->vfp ||
	    t.mode != 2 || t.vm != BL_VM_IDLE || l->boot.vm != BL_VM_IDLE)
		return -ESTALE;
	p->check = "stream-status";
	ret = bl_panel_recheck_underflow(l, &t);
	if (ret)
		return ret;
	p->check = "vm-registers";
	start = readl(l->dsi + DSI_START);
	mask = readl(l->dsi + BL_DSI_INTEN);
	/* Test availability of the word required to wake BEFORE Sleep In. */
	if (start == U32_MAX || mask == U32_MAX ||
	    readl(l->dsi + BL_VM_DATA0) == U32_MAX)
		return -EIO;
	if ((start & ~BIT(0)) || mask)
		return -EBUSY;
	p->check = "bandwidth";
	ret = bl_panel_bandwidth_check(l);
	if (!ret)
		p->check = "guard-ok";
	return ret;
}

static int bl_panel_frames(struct bl8000_link *l)
{
	struct bl_panel_session *p = &panel_pm;
	struct bl8000_refresh sample = { };
	unsigned int i;
	u32 row;
	int ret = -EAGAIN;

	for (i = 0; i < 3; ++i) {
		p->check = "frame-guard";
		ret = bl_panel_guard(l);
		if (ret)
			return ret;
		p->check = "frame-observe";
		ret = observe_rate(l, l->mode, &row, &sample);
		if (!ret) {
			p->check = "frame-recheck";
			return bl_panel_guard(l);
		}
		if (ret != -EAGAIN && ret != -ERANGE)
			return ret;
	}
	return ret;
}

/* The only generic packet is the exact four-byte return to panel page 0.
 * Image +759e68..+759f9c writes the little-endian word to +134. At
 * +759fa4..+75a00c the long transfer uses the byte count in bits 31:16,
 * type 0x29 (generic long write), LONG_PKT bit 1 and VM flags 0x21.
 * A two-byte DCS write includes the one parameter in bits 31:24.
 */
static int bl_panel_packet(const struct bl_panel_sequence *s, bool dcs,
			   const u8 *data, size_t len, u32 *packet)
{
	unsigned int i = s->index;
	u8 cmd;

	if (!data || !len || !packet)
		return -EINVAL;
	if (!s->wake) {
		if (!dcs || len != 1 || i > 1 ||
		    data[0] != (i ? 0x10 : 0x28))
			return -EINVAL;
	} else if (!i) {
		if (dcs || len != 4 || data[0] != 0xff || data[1] != 0x78 ||
		    data[2] != 0x07 || data[3])
			return -EINVAL;
		*packet = BL_VM_IDLE | BIT(1) | (0x29U << 8) | (4U << 16);
		return 0;
	} else {
		if (!dcs)
			return -EINVAL;
		if (lcd.panel == BL8000_PANEL_LS) {
			if (i == 1) {
				if (len != 2 || data[0] != 0x35 || data[1])
					return -EINVAL;
				*packet = BL_VM_IDLE | (0x15U << 8) | (0x35U << 16);
				return 0;
			}
			--i;
		}
		if (len != 1 || i > 2 || data[0] != (i == 1 ? 0x11 : 0x29))
			return -EINVAL;
	}
	cmd = data[0];
	*packet = BL_VM_IDLE | (0x05U << 8) | ((u32)cmd << 16);
	return 0;
}

/* Restore only a quiescent command slot which is still ours. A timeout
 * can follow actual delivery. Do not reuse or replace the payload of an
 * unconfirmed packet; the caller then latches the owner closed. */
static int bl_panel_release_vm(void __iomem *r, u32 packet, bool page,
			       u32 saved, bool sent, bool done)
{
	u32 value;
	int ret = bl8000_display_clocked();

	if (ret)
		return ret;
	value = readl(r + DSI_START);
	if ((value & ~(BIT(0) | DSI_VM_START)) || readl(r + BL_DSI_INTEN))
		return -ESTALE;
	if (value & DSI_VM_START) {
		if (!sent)
			return -EBUSY;
		writel(value & ~DSI_VM_START, r + DSI_START);
	}
	if (readl(r + DSI_START) & ~BIT(0))
		return -EIO;
	if (sent && !done)
		return -ETIMEDOUT;
	if (sent) {
		writel((u32)~DSI_VM_CMD_DONE, r + DSI_INTSTA);
		if (readl(r + DSI_INTSTA) & DSI_VM_CMD_DONE)
			return -EIO;
	}
	value = readl(r + DSI_VM_CMD_CON);
	if (value != packet && value != BL_VM_IDLE)
		return -ESTALE;
	if (value == packet)
		writel(BL_VM_IDLE, r + DSI_VM_CMD_CON);
	if (readl(r + DSI_VM_CMD_CON) != BL_VM_IDLE)
		return -EIO;
	if (page) {
		value = readl(r + BL_VM_DATA0);
		if (value != BL_VM_PAGE0 && value != saved)
			return -ESTALE;
		if (value != saved)
			writel(saved, r + BL_VM_DATA0);
		if (readl(r + BL_VM_DATA0) != saved)
			return -EIO;
	}
	return 0;
}

/* The factory wake suffix starts with the four-byte page selection.
 * Reject a controller without a working DATA0 window while the display
 * is still awake. This rehearsal runs only at PWM zero; it never stages
 * a command header or touches START, so it emits no packet. */
static int bl_panel_data_check(struct bl8000_link *l)
{
	struct bl_panel_session *p = &panel_pm;
	void __iomem *r = l->dsi;
	u32 old, check;
	int ret;

	p->stage = "payload";
	p->payload_verified = false;
	ret = bl_panel_guard(l);
	if (ret)
		return ret;
	old = readl(r + BL_VM_DATA0);
	if (old == U32_MAX)
		return -EIO;
	if (old != BL_VM_PAGE0) {
		writel(BL_VM_PAGE0, r + BL_VM_DATA0);
		check = readl(r + BL_VM_DATA0);
		ret = bl_panel_release_vm(r, BL_VM_IDLE, true, old, false, false);
		if (ret) {
			p->cleanup = ret;
			return ret;
		}
		if (check != BL_VM_PAGE0)
			return -EIO;
	}
	p->payload_verified = true;
	return 0;
}

/* Synchronous CPU emission is a stock mtk_dsi_host_transfer path.
 * Require a fresh positive VM_CMD_DONE, as in the separate stock CMDQ
 * poll +765830..+765864. Merely seeing the previous DONE go low, or
 * observing video frames, cannot by itself qualify an accepted packet. */
static int bl_panel_transmit(void *ctx, bool dcs, const u8 *data, size_t len)
{
	struct bl_panel_sequence *s = ctx;
	struct bl_panel_session *p = &panel_pm;
	void __iomem *r = lcd.dsi;
	int ret, cleanup;
	u32 packet, start, value, saved = 0;
	bool page = !dcs, sent = false, done = false;

	lockdep_assert_held(&link_lock);
	p->stage = "packet";
	ret = bl_panel_packet(s, dcs, data, len, &packet);
	if (ret)
		return ret;
	p->cmd = data[0];
	p->stage = "before-vm";
	ret = bl_panel_guard(&lcd);
	if (ret)
		return ret;
	if (s->index) {
		struct bl8000_scan scan = { .link = &lcd };
		bool moving;

		/* A command completion does not establish continued video.
		 * Observe motion after each delay before the next command. */
		p->stage = "vm-motion";
		scan.initial_y = readl(lcd.rdma + RDMA_OUT_Y);
		if (scan.initial_y > 2460)
			return -EIO;
		ret = readx_poll_timeout(scan_advancing, &scan, moving,
					 moving, 150, 50000);
		if (ret)
			return ret;
		ret = bl_panel_guard(&lcd);
		if (ret)
			return ret;
	}
	start = readl(r + DSI_START);
	if (start & ~BIT(0))
		return -EBUSY;
	p->stage = "vm-word";
	if (page) {
		saved = readl(r + BL_VM_DATA0);
		if (saved == U32_MAX)
			return -EIO;
		writel(BL_VM_PAGE0, r + BL_VM_DATA0);
		if (readl(r + BL_VM_DATA0) != BL_VM_PAGE0) {
			ret = -EIO;
			goto out;
		}
	}
	writel(packet, r + DSI_VM_CMD_CON);
	if (readl(r + DSI_VM_CMD_CON) != packet) {
		ret = -EIO;
		goto out;
	}
	p->stage = "vm-clear";
	/* W0C. Preserve frame/TE, fault and all other status bits. */
	writel((u32)~DSI_VM_CMD_DONE, r + DSI_INTSTA);
	value = readl(r + DSI_INTSTA);
	if ((value & (DSI_VM_CMD_DONE | DSI_STREAM_ERROR)) ||
	    readl(r + BL_DSI_INTEN) || readl(r + DSI_START) != start) {
		ret = -EIO;
		goto out;
	}
	writel(start & ~DSI_VM_START, r + DSI_START);
	if (readl(r + DSI_START) != start) {
		ret = -EIO;
		goto out;
	}
	p->stage = "vm-ack";
	p->submitted++;
	sent = true;
	writel(start | DSI_VM_START, r + DSI_START);
	ret = readl_poll_timeout(r + DSI_INTSTA, value,
				 value & (DSI_VM_CMD_DONE | DSI_STREAM_ERROR),
				 100, BL_VM_TIMEOUT_US);
	if (!ret && (value & DSI_STREAM_ERROR))
		ret = -EIO;
	done = !ret && (value & DSI_VM_CMD_DONE);
out:
	cleanup = bl_panel_release_vm(r, packet, page, saved, sent, done);
	if (cleanup) {
		p->cleanup = cleanup;
		if (!ret) {
			p->stage = "vm-restore";
			ret = cleanup;
		}
	}
	if (!ret) {
		p->done++;
		s->index++;
	}
	return ret;
}

static const struct bl8000_panel_ops bl_panel_sleep_ops = {
	.write = bl_panel_transmit,
};

/* Held in this order: DRM admissions closed, PWM quiesced, scan_lock,
 * link_lock. Control and screen paths also exclude refresh. s2idle
 * already has a frozen console and the preceding light/DRM handoff. */
static int bl_panel_transaction(bool wake, bool arm, bool pm)
{
	struct bl_panel_sequence s = { .wake = wake };
	struct bl_panel_session *p = &panel_pm;
	struct bl8000_link *l = &lcd;
	unsigned int submitted = p->submitted;
	int ret;

	lockdep_assert_held(&link_lock);
	if (p->blocked)
		return -EIO;
	p->source = pm ? "s2idle" : arm ? "control" : "screen";
	p->cleanup = 0;
	p->cmd = 0;
	if (arm) {
		p->rdma_seen = 0;
		p->rdma_acks = 0;
	}
	p->stage = "mode";
	if (!l->mode || rate.blocked || !bl8000_native_requested()) {
		ret = -ENOLINK;
		goto failed;
	}
	if (p->asleep && l->mode->hz != p->hz) {
		ret = -ESTALE;
		goto failed;
	}
	p->hz = l->mode->hz;
	p->stage = "console";
	ret = bl8000_console_match();
	if (ret != 1) {
		ret = ret < 0 ? ret : -EIO;
		goto failed;
	}
	p->stage = "planes";
	ret = bl8000_rate_planes_begin(p->hz);
	if (ret)
		goto failed;
	p->stage = "pre-scan";
	ret = bl_panel_frames(l);
	if (ret)
		goto release;
	if (arm) {
		WRITE_ONCE(p->armed, true);
		p->stage = "armed";
		goto release;
	}
	if (wake != p->asleep) {
		/* A rejected preflight before any command left PWM dark.
		 * Revalidate the video before allowing the first relight. */
		p->stage = "unchanged";
		goto release;
	}
	if (!wake) {
		ret = bl_panel_data_check(l);
		if (ret)
			goto release;
	} else if (!p->payload_verified) {
		p->stage = "payload";
		ret = -ESTALE;
		goto release;
	}
	ret = wake ? bl8000_panel_wake(l->panel, &bl_panel_sleep_ops, &s) :
		     bl8000_panel_sleep(l->panel, &bl_panel_sleep_ops, &s);
	if (ret)
		goto release;
	p->stage = "sequence";
	if (s.index != (wake ? l->panel == BL8000_PANEL_LS ? 4U : 3U : 2U)) {
		ret = -EPROTO;
		goto release;
	}
	p->stage = "post-scan";
	ret = bl_panel_frames(l);
	if (ret)
		goto release;
	p->asleep = !wake;
	bl8000_native_panel_inhibit(!wake);
	if (wake) {
		p->wakes++;
		p->pm_wakes += pm;
		p->stage = "sleep-out";
	} else {
		p->sleeps++;
		p->pm_sleeps += pm;
		p->stage = "sleep-in";
	}
release:
	bl8000_rate_planes_end(p->hz);
failed:
	p->error = ret;
	if (ret && (p->submitted != submitted || p->cleanup)) {
		/* This includes an ambiguous first packet, a failed second
		 * preflight after Display Off, and lost video after sleep.
		 * No blind second command, no reset and no automatic relight. */
		p->blocked = true;
		bl8000_native_panel_inhibit(true);
	}
	return ret;
}

/* Existing Power and brightness behaviour remains available when an
 * open DRM file or a preview prevents a manual sleep transition. A PWM
 * blank is never counted as Sleep In. Never fall back on a failed wake. */
static int bl_panel_screen(bool on)
{
	struct bl_panel_session *p = &panel_pm;
	int ret = -EBUSY;

	mutex_lock(&link_lock);
	if (p->blocked || (on != p->asleep && !p->error)) {
		ret = p->blocked ? -EIO : 0;
		mutex_unlock(&link_lock);
		return ret;
	}
	mutex_unlock(&link_lock);

	/* update_lock and light_lock are held. Never wait backwards on
	 * refresh_lock or bl_access. Hold all three over the transaction. */
	if (!mutex_trylock(&refresh_lock))
		goto unavailable;
	ret = bl8000_kms_rate_begin();
	if (ret) {
		mutex_unlock(&refresh_lock);
		goto unavailable;
	}
	ret = bl8000_console_begin();
	if (ret) {
		bl8000_kms_rate_end(false, false);
		mutex_unlock(&refresh_lock);
		goto unavailable;
	}
	mutex_lock(&link_lock);
	ret = bl_panel_transaction(on, false, false);
	mutex_unlock(&link_lock);
	bl8000_console_end();
	bl8000_kms_rate_end(false, false);
	mutex_unlock(&refresh_lock);
	return ret;

unavailable:
	mutex_lock(&link_lock);
	if (!p->blocked) {
		p->source = "screen";
		p->stage = "busy";
		if (ret == -EBUSY && !on && !p->asleep) {
			if (bl_irq_owns_link())
				bl_irq_conflict(true);
			p->pwm_only++;
			p->stage = "pwm-only";
			ret = 0;
		}
		p->error = ret;
	}
	mutex_unlock(&link_lock);
	return ret;
}

#ifdef CONFIG_BL8000_SYSTEM_SLEEP
/* Native KMS has quiesced before this call. A manually sleeping panel
 * must not be woken just because Linux aborted or completed suspend. */
int bl8000_panel_pm_enter(bool *slept)
{
	int ret = 0;

	*slept = false;
	if (!bl_panel_manual())
		return 0;
	if (!mutex_trylock(&refresh_lock))
		return -EBUSY;
	mutex_lock(&link_lock);
	if (!panel_pm.asleep && !panel_pm.blocked) {
		ret = bl_panel_transaction(false, false, true);
		*slept = !ret || panel_pm.blocked;
	} else if (panel_pm.blocked) {
		/* Tell rollback not to relight an unconfirmed panel. */
		*slept = true;
		ret = -EIO;
	}
	mutex_unlock(&link_lock);
	mutex_unlock(&refresh_lock);
	return ret;
}

int bl8000_panel_pm_exit(void)
{
	int ret = -EIO;

	if (!mutex_trylock(&refresh_lock))
		return -EBUSY;
	mutex_lock(&link_lock);
	if (panel_pm.armed && panel_pm.asleep && !panel_pm.blocked)
		ret = bl_panel_transaction(true, false, true);
	mutex_unlock(&link_lock);
	mutex_unlock(&refresh_lock);
	return ret;
}
#endif

static ssize_t panel_sleep_show(struct kobject *kobj,
				struct kobj_attribute *attr, char *buf)
{
	const struct bl_panel_session *p = &panel_pm;
	ssize_t n;

	mutex_lock(&link_lock);
	n = scnprintf(buf, PAGE_SIZE,
		      "mode=%s state=%s armed=%u blocked=%u stage=%s error=%d cleanup=%d "
		      "source=%s check=%s panel=%s hz=%u cmd=%02x submitted=%u done=%u "
		      "sleeps=%u wakes=%u pm_sleeps=%u pm_wakes=%u pwm_only=%u payload_verified=%u "
		      "rdma_seen=%x rdma_acks=%u\n",
		      p->armed ? "manual" : "default",
		      p->blocked ? "unknown" : p->asleep ? "asleep" : "awake",
		      p->armed, p->blocked, p->stage, p->error, p->cleanup,
		      p->source, p->check, lcd.panel == BL8000_PANEL_DJ ? "DJ" : "LS",
		      p->hz, p->cmd, p->submitted, p->done, p->sleeps, p->wakes,
		      p->pm_sleeps, p->pm_wakes, p->pwm_only, p->payload_verified,
		      p->rdma_seen, p->rdma_acks);
	mutex_unlock(&link_lock);
	return n;
}

static ssize_t panel_sleep_store(struct kobject *kobj, struct kobj_attribute *attr,
				 const char *buf, size_t len)
{
	bool arm;
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (!bl8000_native_requested())
		return -EOPNOTSUPP;
	if (!len || len > 7 || memchr(buf, 0, len))
		return -EINVAL;
	if (sysfs_streq(buf, "arm"))
		arm = true;
	else if (sysfs_streq(buf, "disarm"))
		arm = false;
	else
		return -EINVAL;
	if (!mutex_trylock(&refresh_lock))
		return -EBUSY;
	ret = bl8000_kms_rate_begin();
	if (ret)
		goto unlock;
	if (arm) {
		ret = bl8000_native_panel_ready();
		if (ret)
			goto kms;
	}
	ret = bl8000_light_begin();
	if (ret)
		goto kms;
	ret = bl8000_console_begin();
	if (ret)
		goto light;
	mutex_lock(&link_lock);
	if (panel_pm.blocked || panel_pm.asleep)
		ret = panel_pm.blocked ? -EIO : -EBUSY;
	else if (arm)
		ret = bl_panel_transaction(false, true, false);
	else {
		WRITE_ONCE(panel_pm.armed, false);
		panel_pm.source = "control";
		panel_pm.stage = "disarmed";
		panel_pm.cmd = 0;
		panel_pm.error = 0;
	}
	mutex_unlock(&link_lock);
	bl8000_console_end();
light:
	bl8000_light_end();
kms:
	bl8000_kms_rate_end(false, false);
unlock:
	mutex_unlock(&refresh_lock);
	return ret ? ret : (ssize_t)len;
}

static struct kobj_attribute panel_sleep_attr =
	__ATTR(panel_sleep, 0600, panel_sleep_show, panel_sleep_store);

static void __init bl_panel_register(struct kobject *dir)
{
	if (sysfs_create_file(dir, &panel_sleep_attr.attr))
		pr_warn("BL8000: panel sleep control unavailable\n");
}
